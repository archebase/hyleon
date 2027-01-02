#include "hyleon/storage/index/index_incremental.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/dag/submit.hpp"
#include "hyleon/dag/plan_renderer.hpp"
#include "hyleon/dag/v1/plan.pb.h"
#include "hyleon/scenario/add_index/v1/add_index.pb.h"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/common/dag_ids.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::storage {

namespace {
using ::hyleon::metadata::CatalogInfo;
using ::hyleon::metadata::IndexInfo;
using ::hyleon::metadata::SchemaInfo;
using ::hyleon::metadata::TableInfo;

void SetStringProperty(google::protobuf::Struct* props, const string& key, const string& value) {
  (*props->mutable_fields())[key].set_string_value(value);
}

void SetBoolProperty(google::protobuf::Struct* props, const string& key, bool value) {
  (*props->mutable_fields())[key].set_bool_value(value);
}

void SetNumberProperty(google::protobuf::Struct* props, const string& key, double value) {
  (*props->mutable_fields())[key].set_number_value(value);
}

::hyleon::dag::v1::ExchangeSpec MakeGatherExchangeSpec(const string& exchange_id,
                                                       const string& table_text,
                                                       const string& from_stage,
                                                       const string& to_stage) {
  ::hyleon::dag::v1::ExchangeSpec spec;
  spec.set_exchange_id(exchange_id);
  spec.set_kind(::hyleon::dag::v1::EXCHANGE_KIND_GATHER);
  spec.mutable_partitioning()->set_type(::hyleon::dag::v1::PARTITIONING_UNPARTITIONED);
  spec.set_delivery(::hyleon::dag::v1::EXCHANGE_DELIVERY_MATERIALIZE);
  spec.set_barrier(true);
  spec.set_transport(::hyleon::dag::v1::EXCHANGE_TRANSPORT_ARROW_FLIGHT);
  spec.set_from_stage(from_stage);
  spec.set_to_stage(to_stage);
  auto* destination = spec.add_destinations();
  destination->set_stage_id(to_stage);
  destination->set_task_index(0);
  destination->set_partition_index(0);
  (void)table_text;
  return spec;
}

string IndexColumnsJsonOne(const string& column) {
  return ::hyleon::common::JsonQuotedArray(vector<string>{column});
}

string IndexDetailsJsonLocal(const string& params_json) {
  auto text = ::hyleon::common::TrimSpaceCopy(params_json);
  if (text.empty() || text == "{}") {
    return "{}";
  }
  const string key = "\"metric_type\"";
  auto at = text.find(key);
  while (at != string::npos) {
    auto quote = at + key.size();
    while (quote < text.size() && text[quote] != '"') {
      quote++;
    }
    if (quote >= text.size()) {
      break;
    }
    auto end_quote = text.find('"', quote + 1);
    if (end_quote == string::npos) {
      break;
    }
    for (auto i = quote + 1; i < end_quote; i++) {
      text[i] = ::hyleon::common::UnfoldAscii(text[i]);
    }
    at = text.find(key, end_quote + 1);
  }
  return text;
}

void ResolveTargetTable(ClientContext& context, const string& catalog_name,
                        const string& schema_name, const string& table_name,
                        LanceTableEntry*& out_entry) {
  auto& entry = Catalog::GetEntry(
      context, CatalogType::TABLE_ENTRY,
      QualifiedName(Identifier(catalog_name), Identifier(schema_name), Identifier(table_name)));
  auto* lance = TryAsLanceTableEntry(entry);
  if (lance == nullptr) {
    throw NotImplementedException(
        "CREATE INDEX only supports tables backed by Lance; \"%s.%s.%s\" is not one", catalog_name,
        schema_name, table_name);
  }
  out_entry = lance;
}

struct LanceIndexApplyBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string index_name;
  string column;
  string index_type;
  string params_json;
  string options_json;
  string mode;
  bool replace = false;
  bool if_not_exists = false;
  bool has_fragment_filter = false;
  bool no_op = false;
  bool had_existing = false;
  bool is_replace = false;
  bool explain = false;
  bool explain_analyze = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    auto copy = make_uniq<LanceIndexApplyBindData>();
    copy->catalog = catalog;
    copy->schema = schema;
    copy->table = table;
    copy->index_name = index_name;
    copy->column = column;
    copy->index_type = index_type;
    copy->params_json = params_json;
    copy->options_json = options_json;
    copy->mode = mode;
    copy->replace = replace;
    copy->if_not_exists = if_not_exists;
    copy->has_fragment_filter = has_fragment_filter;
    copy->no_op = no_op;
    copy->had_existing = had_existing;
    copy->is_replace = is_replace;
    copy->explain = explain;
    copy->explain_analyze = explain_analyze;
    copy->table_id = table_id;
    copy->index_id = index_id;
    copy->index_version = index_version;
    copy->table_text = table_text;
    return copy;
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceIndexApplyBindData>();
    return catalog == other.catalog && schema == other.schema && table == other.table &&
           index_name == other.index_name && column == other.column &&
           index_type == other.index_type && params_json == other.params_json &&
           options_json == other.options_json && mode == other.mode && replace == other.replace &&
           if_not_exists == other.if_not_exists &&
           has_fragment_filter == other.has_fragment_filter && no_op == other.no_op &&
           explain == other.explain && explain_analyze == other.explain_analyze;
  }
};

struct LanceIndexApplyState final : public GlobalTableFunctionState {
  vector<uint64_t> fragment_ids;
  bool executed = false;
  string mode;
  string target;
  string metrics;

  [[nodiscard]] idx_t MaxThreads() const override {
    return 1;
  }
};

unique_ptr<LanceIndexApplyBindData> BindLanceIndexApply(ClientContext& context,
                                                        const vector<Value>& scalars,
                                                        vector<LogicalType>& return_types,
                                                        vector<Identifier>& names) {
  if (scalars.size() != 12) {
    throw BinderException("CREATE INDEX plan requires 12 scalar inputs");
  }
  auto arg = [&](idx_t idx) -> const Value& {
    if (scalars[idx].IsNull()) {
      throw BinderException("CREATE INDEX plan input %llu cannot be NULL",
                            static_cast<uint64_t>(idx));
    }
    return scalars[idx];
  };
  auto catalog = arg(0).GetValue<string>();
  auto schema = arg(1).GetValue<string>();
  auto table = arg(2).GetValue<string>();
  auto index_name = arg(3).GetValue<string>();
  auto column = arg(4).GetValue<string>();
  auto index_type = arg(5).GetValue<string>();
  auto params_json = arg(6).GetValue<string>();
  auto options_json = arg(7).GetValue<string>();
  auto mode = ::hyleon::common::FoldAscii(arg(8).GetValue<string>());
  auto replace = arg(9).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
  auto if_not_exists = arg(10).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
  auto has_fragment_filter = arg(11).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();

  if (!MetadataStoreConfigured(context)) {
    throw CatalogException("CREATE INDEX requires the metadata store to be configured");
  }
  auto& store = GetMetadataStore(context);
  const auto snapshot_tsn = LanceEnsureRegistrySnapshot(context, store);
  IndexInfo existing;
  const bool has_existing = snapshot_tsn > 0
                                ? store.GetIndexAtSnapshot(index_name, snapshot_tsn, existing)
                                : store.GetIndex(index_name, existing);

  const bool has_target = !catalog.empty() || !schema.empty() || !table.empty();
  if (!has_target) {
    if (!has_existing) {
      ThrowLanceIndexMissing(index_name);
    }
    ::hyleon::metadata::ResolvedTableEntry resolved;
    if (!::hyleon::metadata::ResolveTableById(store, existing.table_id, resolved)) {
      ThrowLanceIndexMissing(index_name);
    }
    catalog = resolved.catalog.name;
    schema = resolved.schema.name;
    table = resolved.table.name;
  }
  if (catalog.empty() || schema.empty() || table.empty()) {
    throw BinderException("CREATE INDEX requires ON <table>");
  }

  LanceTableEntry* lance_entry = nullptr;
  ResolveTargetTable(context, catalog, schema, table, lance_entry);
  lance_entry->CheckCatalogWritable("CREATE INDEX");
  ::hyleon::metadata::ResolvedTableEntry resolved;
  if (!::hyleon::metadata::ResolveCatalogTable(store, catalog, schema, table, resolved)) {
    throw NotImplementedException(
        "Cannot create an index on %s.%s.%s: indexes are catalog objects, so the table has to be "
        "registered in a catalog created by CREATE DATABASE",
        catalog, schema, table);
  }
  const CatalogInfo catalog_row = resolved.catalog;
  const SchemaInfo schema_row = resolved.schema;
  const TableInfo table_row = resolved.table;
  RequireLanceTableOwner(context, table_row.id, catalog, schema, table, "CREATE INDEX");
  if (has_existing && existing.table_id != table_row.id) {
    ThrowLanceIndexExists(index_name);
  }

  if (!index_type.empty()) {
    index_type = NormalizeLanceIndexType(index_type);
  }
  if (mode == "create") {
    if (column.empty()) {
      throw BinderException("CREATE INDEX requires a column");
    }
    if (index_type.empty()) {
      index_type = "BTREE";
    }
  }

  bool no_op = false;
  bool is_replace = false;
  if (has_existing) {
    const auto existing_columns = ::hyleon::common::DecodeIndexColumnsJson(existing.columns_json);
    if (mode == "create") {
      if (replace) {
        is_replace = true;
      } else if (if_not_exists) {
        no_op = true;
      } else {
        ThrowLanceIndexExists(index_name);
      }
    } else if (mode == "append") {
      if (!column.empty() && column != existing_columns) {
        throw BinderException("Index \"%s\" is on column %s, not %s", index_name, existing_columns,
                              column);
      }
      if (column.empty()) {
        column = existing_columns;
      }
      if (!index_type.empty() &&
          NormalizeLanceIndexType(index_type) != NormalizeLanceIndexType(existing.index_type)) {
        throw BinderException("Index \"%s\" has type %s, not %s", index_name, existing.index_type,
                              index_type);
      }
      if (index_type.empty()) {
        index_type = existing.index_type;
      }
      if (!params_json.empty() &&
          IndexDetailsJsonLocal(params_json) !=
              (existing.details_json.empty() ? string("{}") : existing.details_json)) {
        throw BinderException("Index \"%s\" already exists with different parameters", index_name);
      }
      if (params_json.empty()) {
        params_json = existing.params_json;
      }
    } else {
      if (!column.empty() && column != existing_columns) {
        throw BinderException("Index \"%s\" is on column %s, not %s", index_name, existing_columns,
                              column);
      }
      if (!index_type.empty() &&
          NormalizeLanceIndexType(index_type) != NormalizeLanceIndexType(existing.index_type)) {
        throw BinderException("Index \"%s\" has type %s, not %s", index_name, existing.index_type,
                              index_type);
      }
      column = existing_columns;
      index_type = existing.index_type;
      params_json = existing.params_json;
    }
  } else {
    if (mode == "create" || mode == "append") {
      if (column.empty()) {
        throw BinderException("CREATE INDEX requires ON <table> and a column");
      }
      if (index_type.empty()) {
        index_type = "BTREE";
      }
    } else {
      ThrowLanceIndexMissing(index_name);
    }
  }
  if (mode == "retrain" || mode == "consolidate") {
    const auto is_vector = index_type.starts_with("IVF_") || index_type.find("IVF") != string::npos;
    if (!is_vector) {
      throw BinderException("mode=%s only applies to vector indexes, not %s", mode, index_type);
    }
  }

  return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
  names = {Identifier("Mode"), Identifier("Target"), Identifier("MetricsJSON")};
  auto result = make_uniq<LanceIndexApplyBindData>();
  result->catalog = std::move(catalog);
  result->schema = std::move(schema);
  result->table = std::move(table);
  result->index_name = std::move(index_name);
  result->column = std::move(column);
  result->index_type = std::move(index_type);
  result->params_json = std::move(params_json);
  result->options_json = std::move(options_json);
  result->mode = std::move(mode);
  result->replace = replace;
  result->if_not_exists = if_not_exists;
  result->has_fragment_filter = has_fragment_filter;
  result->no_op = no_op;
  result->had_existing = has_existing;
  result->is_replace = is_replace;
  if (result->if_not_exists && result->options_json.size() >= 2 &&
      result->options_json.back() == '}') {
    result->options_json.insert(result->options_json.size() - 1, ",\"if_not_exists\":true");
  }
  result->table_id = table_row.id;
  if (has_existing) {
    result->index_id = existing.id;
    result->index_version = existing.version;
  }
  result->table_text = result->catalog + "." + result->schema + "." + result->table;
  if (result->has_fragment_filter && !result->no_op) {
    CheckLanceStatementIsAutoCommit(context);
    LanceTableEntry* flush_table = nullptr;
    ResolveTargetTable(context, result->catalog, result->schema, result->table, flush_table);
    string display_uri;
    auto* flush_store = flush_table->RegistryStore();
    auto alter = LanceBeginTrackedTableAlter(context, *flush_table);
    LanceInvalidateDatasetCacheForTable(context, *flush_table);
    auto dataset = LanceOpenTableDataset(context, *flush_table, display_uri, false);
    LanceCompactMemWalBeforeIndex(dataset.Handle(), !context.transaction.IsAutoCommit());
    alter.Finish(context, flush_table->DatasetUri());
    LanceSyncTableIndexMetadata(context, *flush_table, display_uri, dataset.Handle());
    if (alter.tracked) {
      LanceRefreshAutoCommitSnapshot(context, flush_table->catalog, *flush_store);
    }
  }
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceIndexApplyInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceIndexApplyState>();
}

OperatorResultType LanceIndexApplyInOut([[maybe_unused]] ExecutionContext& context,
                                        TableFunctionInput& data, DataChunk& input,
                                        DataChunk& output) {
  const auto& bind_data = data.bind_data->Cast<LanceIndexApplyBindData>();
  auto& state = data.global_state->Cast<LanceIndexApplyState>();
  if (!bind_data.has_fragment_filter) {
    output.SetChildCardinality(0);
    return OperatorResultType::NEED_MORE_INPUT;
  }
  for (idx_t row = 0; row < input.size(); row++) {
    const auto value = input.GetValue(0, row);
    if (value.IsNull()) {
      throw InvalidInputException("fragment query returned NULL fragment_id");
    }
    const auto fragment = value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
    if (fragment == std::numeric_limits<int64_t>::min()) {
      continue;
    }
    if (fragment < 0 || static_cast<uint64_t>(fragment) >
                            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
      throw InvalidInputException("fragment_id is outside the supported range: %lld", fragment);
    }
    state.fragment_ids.push_back(static_cast<uint64_t>(fragment));
  }
  output.SetChildCardinality(0);
  return OperatorResultType::NEED_MORE_INPUT;
}

struct ResolvedServerlessIndexTarget {
  LanceTableEntry* table = nullptr;
  TableInfo table_row;
  int64_t snapshot_tsn = 0;
};

ResolvedServerlessIndexTarget ResolveServerlessIndexTarget(
    ClientContext& context, const LanceIndexApplyBindData& bind_data) {
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::ResolvedTableEntry resolved;
  if (!::hyleon::metadata::ResolveCatalogTable(store, bind_data.catalog, bind_data.schema,
                                               bind_data.table, resolved)) {
    throw CatalogException("Table \"%s\" is not registered", bind_data.table_text);
  }
  LanceTableEntry* table = nullptr;
  ResolveTargetTable(context, bind_data.catalog, bind_data.schema, bind_data.table, table);
  table->CheckCatalogWritable("CREATE INDEX");
  RequireLanceTableOwner(context, resolved.table.id, bind_data.catalog, bind_data.schema,
                         bind_data.table, "CREATE INDEX");
  ResolvedServerlessIndexTarget target;
  target.table = table;
  target.table_row = resolved.table;
  target.snapshot_tsn = LanceEnsureTransactionSnapshot(context, table->catalog, store);
  return target;
}

struct ServerlessIndexPlanBuild {
  ::hyleon::dag::v1::DistributedPlan plan;
  ::hyleon::dag::PlanSubmitRequest request;
  string target;
  bool no_op = false;
};

ServerlessIndexPlanBuild BuildServerlessIndexPlan(ClientContext& context,
                                                  const LanceIndexApplyBindData& bind_data,
                                                  LanceTableEntry* table,
                                                  const TableInfo& table_row,
                                                  int64_t snapshot_tsn) {
  ServerlessIndexPlanBuild build;
  string display_uri;
  LanceInvalidateDatasetCacheForTable(context, *table);
  auto dataset = LanceOpenTableDataset(context, *table, display_uri, false);
  if (!dataset) {
    throw IOException("Failed to open Lance dataset for serverless CREATE INDEX" +
                      LanceFormatErrorSuffix());
  }
  build.target = display_uri;
  if (bind_data.no_op) {
    build.no_op = true;
    return build;
  }
  if (bind_data.mode != "create") {
    throw NotImplementedException(
        "Serverless Add Index currently supports mode=create only (requested mode=%s)",
        bind_data.mode.c_str());
  }
  char* fragments_json = nullptr;
  const auto fragment_rc = lance_dataset_fragment_ids_json(dataset.Handle(), &fragments_json);
  if (fragment_rc != 0) {
    throw IOException("Failed to list fragments for serverless CREATE INDEX" +
                      LanceFormatErrorSuffix());
  }
  string fragment_text = fragments_json != nullptr ? LanceTakeFfiString(fragments_json) : "[]";
  duckdb_yyjson::yyjson_read_err json_error{};
  JSONDocument fragment_doc =
      JSONDocument::Parse(fragment_text, duckdb_yyjson::YYJSON_READ_NOFLAG, json_error);
  if (!fragment_doc) {
    throw IOException("Fragment list is invalid JSON: %s", FormatJSONError(json_error));
  }
  ::hyleon::scenario::add_index::v1::AddIndexPlanSpec spec;
  spec.set_catalog(bind_data.catalog);
  spec.set_schema(bind_data.schema);
  spec.set_table(bind_data.table);
  spec.set_index_name(bind_data.index_name);
  spec.set_column(bind_data.column);
  spec.set_index_type(bind_data.index_type);
  spec.set_params_json(bind_data.params_json);
  spec.set_options_json(bind_data.options_json);
  spec.set_mode(bind_data.mode);
  spec.set_replace(bind_data.replace);
  spec.set_if_not_exists(bind_data.if_not_exists);
  spec.set_table_id(table_row.id);
  spec.set_base_dataset_version(lance_dataset_version(dataset.Handle()));

  auto& plan = build.plan;
  const string query_id = ::hyleon::common::GenerateQueryId();
  const string plan_id = ::hyleon::common::PlanIdForQuery(query_id);
  const string stage1_id = ::hyleon::common::StageIdForQuery(query_id, 1);
  const string stage2_id = ::hyleon::common::StageIdForQuery(query_id, 2);
  const string exchange_id = ::hyleon::common::ExchangeIdForQuery(query_id, 1);
  const string local_exchange_id = ::hyleon::common::ExchangeIdForQuery(query_id, 0);
  plan.set_plan_id(plan_id);
  plan.set_plan_kind(::hyleon::dag::v1::PLAN_KIND_ADD_INDEX);
  plan.set_scenario_spec_type_url("type.googleapis.com/hyleon.scenario.add_index.v1.AddIndexPlanSpec");
  spec.SerializeToString(plan.mutable_scenario_spec());
  const string table_text = bind_data.catalog + "." + bind_data.schema + "." + bind_data.table;
  const auto exchange_spec =
      MakeGatherExchangeSpec(exchange_id, table_text, stage1_id, stage2_id);

  auto* stage1 = plan.add_stages();
  stage1->set_plan_id(plan_id);
  stage1->set_stage_id(stage1_id);
  stage1->set_stage_no(1);
  stage1->set_plan_kind(::hyleon::dag::v1::PLAN_KIND_ADD_INDEX);
  stage1->set_stage_kind(::hyleon::dag::v1::STAGE_KIND_EXECUTE);
  stage1->set_name("build_index_fragments");
  {
    auto* local = stage1->add_inputs();
    local->set_exchange_id(local_exchange_id);
    local->set_kind(::hyleon::dag::v1::EXCHANGE_KIND_LOCAL);
    local->mutable_partitioning()->set_type(::hyleon::dag::v1::PARTITIONING_FRAGMENT);
    local->mutable_partitioning()->add_expressions("fragment_id");
    local->set_delivery(::hyleon::dag::v1::EXCHANGE_DELIVERY_STREAM);
    local->set_barrier(false);
    local->set_from_stage(stage1_id);
    local->set_to_stage(stage1_id);
  }
  *stage1->add_outputs() = exchange_spec;
  {
    auto* dag = stage1->mutable_operator_dag();
    dag->set_root_operator_id("op_exchange_writer");
    auto* writer = dag->add_nodes();
    writer->set_id("op_exchange_writer");
    writer->set_name("ExchangeWriter");
    SetStringProperty(writer->mutable_properties(), "exchange_id", exchange_id);
    SetStringProperty(writer->mutable_properties(), "kind", "GATHER");
    SetStringProperty(writer->mutable_properties(), "partitioning", "UNPARTITIONED");
    SetStringProperty(writer->mutable_properties(), "transport", "arrow_flight");
    SetStringProperty(writer->mutable_properties(), "delivery", "materialize");
    SetBoolProperty(writer->mutable_properties(), "barrier", true);
    auto* build_node = dag->add_nodes();
    build_node->set_id("op_index_build");
    build_node->set_name("LanceIndexBuild");
    SetStringProperty(build_node->mutable_properties(), "index", bind_data.index_name);
    SetStringProperty(build_node->mutable_properties(), "type", bind_data.index_type);
    SetStringProperty(build_node->mutable_properties(), "column", bind_data.column);
    auto* source = dag->add_nodes();
    source->set_id("op_fragment_source");
    source->set_name("FragmentSource");
    SetStringProperty(source->mutable_properties(), "table", table_text);
    SetNumberProperty(source->mutable_properties(), "snapshot_version",
                      static_cast<double>(lance_dataset_version(dataset.Handle())));
    auto* edge1 = dag->add_edges();
    edge1->set_from("op_exchange_writer");
    edge1->set_to("op_index_build");
    auto* edge2 = dag->add_edges();
    edge2->set_from("op_index_build");
    edge2->set_to("op_fragment_source");
  }
  vector<string> fragment_task_ids;
  uint32_t task_no = 0;
  ForEachJSONArrayItem(fragment_doc.Root(), [&](duckdb_yyjson::yyjson_val* item) {
    const auto fragment_id = TryReadJSONInt64(JSONField(item, "fragment_id"));
    if (!fragment_id.has_value() || *fragment_id < 0) {
      throw IOException("Fragment list contains an invalid fragment_id");
    }
    const string task_id =
        ::hyleon::common::TaskIdForStage(stage1_id, ++task_no);
    fragment_task_ids.push_back(task_id);
    auto* task = stage1->add_tasks();
    task->set_task_id(task_id);
    task->set_operator_name("LanceIndexBuild");
    task->set_partition_key(std::to_string(*fragment_id));
    ::hyleon::scenario::add_index::v1::FragmentIndexTaskParams params;
    *params.mutable_spec() = spec;
    params.set_fragment_id(static_cast<uint64_t>(*fragment_id));
    task->mutable_params()->PackFrom(params);
  });
  if (fragment_task_ids.empty()) {
    throw InvalidInputException("Serverless CREATE INDEX found no fragments to index");
  }

  auto* stage2 = plan.add_stages();
  stage2->set_plan_id(plan_id);
  stage2->set_stage_id(stage2_id);
  stage2->set_stage_no(2);
  stage2->set_plan_kind(::hyleon::dag::v1::PLAN_KIND_ADD_INDEX);
  stage2->set_stage_kind(::hyleon::dag::v1::STAGE_KIND_FINALIZE);
  stage2->set_name("finalize_index");
  stage2->add_depends_on_stage_ids(stage1_id);
  *stage2->add_inputs() = exchange_spec;
  {
    auto* dag = stage2->mutable_operator_dag();
    dag->set_root_operator_id("op_index_finalize");
    auto* finalize = dag->add_nodes();
    finalize->set_id("op_index_finalize");
    finalize->set_name("LanceIndexFinalize");
    SetStringProperty(finalize->mutable_properties(), "index", bind_data.index_name);
    SetStringProperty(finalize->mutable_properties(), "type", bind_data.index_type);
    SetStringProperty(finalize->mutable_properties(), "phases", "FinalizeIndex -> CommitIndex");
    SetStringProperty(finalize->mutable_properties(), "transaction", "metadata");
    auto* reader = dag->add_nodes();
    reader->set_id("op_exchange_reader");
    reader->set_name("ExchangeReader");
    SetStringProperty(reader->mutable_properties(), "exchange_id", exchange_id);
    SetStringProperty(reader->mutable_properties(), "kind", "GATHER");
    SetStringProperty(reader->mutable_properties(), "partitioning", "UNPARTITIONED");
    SetStringProperty(reader->mutable_properties(), "transport", "arrow_flight");
    SetStringProperty(reader->mutable_properties(), "from_stage", stage1_id);
    auto* edge = dag->add_edges();
    edge->set_from("op_index_finalize");
    edge->set_to("op_exchange_reader");
  }
  auto* finalize_task = stage2->add_tasks();
  finalize_task->set_task_id(::hyleon::common::TaskIdForStage(stage2_id, 1));
  finalize_task->set_operator_name("LanceIndexFinalize");
  ::hyleon::scenario::add_index::v1::FinalizeIndexTaskParams finalize_params;
  *finalize_params.mutable_spec() = spec;
  finalize_params.mutable_fragment_task_ids()->Add(fragment_task_ids.begin(),
                                                   fragment_task_ids.end());
  finalize_task->mutable_params()->PackFrom(finalize_params);

  plan.SerializeToString(&build.request.plan_proto);
  build.request.command = "CREATE INDEX";
  build.request.sql_text = "CREATE INDEX " + bind_data.index_name + " ON " + table_text +
                           " USING " + bind_data.index_type + " (" + bind_data.column + ")";
  build.request.table_catalog = bind_data.catalog;
  build.request.table_schema = bind_data.schema;
  build.request.table_name = bind_data.table;
  build.request.table_id = table_row.id;
  build.request.base_dataset_version = lance_dataset_version(dataset.Handle());
  build.request.base_tsn = snapshot_tsn;
  return build;
}

void SubmitServerlessIndex(ClientContext& context, const LanceIndexApplyBindData& bind_data,
                           LanceTableEntry* table, const TableInfo& table_row,
                           int64_t snapshot_tsn, string& out_mode, string& out_target,
                           string& out_metrics) {
  out_mode = bind_data.mode;
  ServerlessIndexPlanBuild build =
      BuildServerlessIndexPlan(context, bind_data, table, table_row, snapshot_tsn);
  out_target = build.target;
  if (build.no_op) {
    out_metrics = "{}";
    return;
  }
  const auto submitted = ::hyleon::dag::SubmitPlan(build.request);
  if (!submitted.ok) {
    if (submitted.error_sqlstate == "40001") {
      throw SerializationException("Index \"%s\" changed concurrently: retry CREATE INDEX: %s",
                                   bind_data.index_name.c_str(),
                                   submitted.error_message.c_str());
    }
    throw IOException("Serverless CREATE INDEX failed: %s", submitted.error_message.c_str());
  }
  out_metrics = submitted.metrics_json.empty() ? "{}" : submitted.metrics_json;
  LanceInvalidateDatasetCacheForTable(context, *table);
  try {
    if (context.transaction.IsAutoCommit()) {
      LanceRefreshAutoCommitSnapshot(context, table->catalog, *table->RegistryStore());
    }
  } catch (...) {
  }
}

void ExecuteIndexApply(ClientContext& context, const LanceIndexApplyBindData& bind_data,
                       const vector<uint64_t>& fragment_ids, string& out_mode, string& out_target,
                       string& out_metrics) {
  out_mode = bind_data.mode;
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::ResolvedTableEntry resolved_table;
  if (!::hyleon::metadata::ResolveCatalogTable(store, bind_data.catalog, bind_data.schema,
                                               bind_data.table, resolved_table)) {
    throw CatalogException("Table \"%s\" is not registered", bind_data.table_text);
  }
  const CatalogInfo catalog_row = resolved_table.catalog;
  const SchemaInfo schema_row = resolved_table.schema;
  const TableInfo table_row = resolved_table.table;
  LanceTableEntry* table = nullptr;
  ResolveTargetTable(context, bind_data.catalog, bind_data.schema, bind_data.table, table);
  table->CheckCatalogWritable("CREATE INDEX");
  RequireLanceTableOwner(context, table_row.id, bind_data.catalog, bind_data.schema,
                         bind_data.table, "CREATE INDEX");

  const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, table->catalog, store);
  const string dataset_path = table->DatasetUri();
  auto& table_catalog = table->catalog;
  if (::hyleon::dag::HasPlanSubmitter()) {
    SubmitServerlessIndex(context, bind_data, table, table_row, snapshot_tsn, out_mode, out_target,
                          out_metrics);
    return;
  }
  auto alter = LanceBeginTrackedTableAlter(context, *table);

  string display_uri;
  LanceInvalidateDatasetCacheForTable(context, *table);
  auto dataset = LanceOpenTableDataset(context, *table, display_uri, false);
  out_target = display_uri;

  const bool explicit_empty = bind_data.has_fragment_filter && fragment_ids.empty();
  if (!bind_data.no_op && !explicit_empty) {
    LanceCompactMemWalBeforeIndex(dataset.Handle(), !context.transaction.IsAutoCommit());
  }
  if (explicit_empty) {
    IndexInfo existing;
    const bool exists = snapshot_tsn > 0
                            ? store.GetIndexAtSnapshot(bind_data.index_name, snapshot_tsn, existing)
                            : store.GetIndex(bind_data.index_name, existing);
    if (!exists) {
      throw InvalidInputException(
          "CREATE INDEX mode=append selected no fragments for new index \"%s\"",
          bind_data.index_name);
    }
  }

  static const uint64_t empty_fragment = 0;
  const uint64_t* ids_ptr = nullptr;
  size_t ids_len = 0;
  if (bind_data.has_fragment_filter) {
    ids_ptr = fragment_ids.empty() ? &empty_fragment : fragment_ids.data();
    ids_len = fragment_ids.size();
  }
  const char* const column_ptr = bind_data.column.empty() ? nullptr : bind_data.column.c_str();
  const char* const type_ptr =
      bind_data.index_type.empty() ? nullptr : bind_data.index_type.c_str();
  const char* const params_ptr =
      bind_data.params_json.empty() ? nullptr : bind_data.params_json.c_str();
  const char* const options_ptr =
      bind_data.options_json.empty() ? nullptr : bind_data.options_json.c_str();
  char* metrics_ptr = nullptr;
  const auto rc = lance_dataset_apply_index_change(dataset.Handle(), bind_data.index_name.c_str(),
                                                   column_ptr, type_ptr, params_ptr, options_ptr,
                                                   ids_ptr, ids_len, &metrics_ptr);
  if (rc != 0) {
    const auto error = LanceFormatErrorSuffix();
    if (error.find("conflict") != string::npos || error.find("Conflict") != string::npos ||
        error.find("retry") != string::npos || error.find("Retry") != string::npos) {
      throw SerializationException("Index \"%s\" changed concurrently: retry CREATE INDEX%s",
                                   bind_data.index_name, error);
    }
    throw IOException("Failed to apply Lance index change" + error);
  }
  out_metrics = "{}";
  if (metrics_ptr != nullptr) {
    out_metrics = LanceTakeFfiString(metrics_ptr);
  }
  dataset = LanceDatasetHandle();
  LanceInvalidateDatasetCacheForTable(context, *table);
  alter.Finish(context, dataset_path);

  if ((bind_data.mode == "create" && bind_data.is_replace) ||
      (!bind_data.had_existing && (bind_data.mode == "create" || bind_data.mode == "append"))) {
    IndexInfo existing_index;
    const bool exists = snapshot_tsn > 0 ? store.GetIndexAtSnapshot(bind_data.index_name,
                                                                    snapshot_tsn, existing_index)
                                         : store.GetIndex(bind_data.index_name, existing_index);
    if (!exists || bind_data.is_replace) {
      LanceRecordDdlCreateIndex(context, table_catalog, store, table_row.id, bind_data.index_name,
                                bind_data.index_type, IndexColumnsJsonOne(bind_data.column),
                                bind_data.params_json, IndexDetailsJsonLocal(bind_data.params_json),
                                exists);
    }
  }

  auto refreshed = LanceOpenTableDataset(context, *table, display_uri);
  ::hyleon::metadata::ResolvedTableEntry refreshed_row;
  const auto resolved = ::hyleon::metadata::ResolveCatalogTable(
      store, bind_data.catalog, bind_data.schema, bind_data.table, refreshed_row);
  if (resolved && refreshed.Handle() != nullptr) {
    LanceSyncTableIndexMetadataRow(context, refreshed_row.table, refreshed.Handle());
  }
  LanceMarkIndexMetadataChanged(context, table_catalog);
  out_mode = bind_data.mode;
  (void)table_row;
}

struct LanceIndexExplainState final : public GlobalTableFunctionState {
  vector<pair<string, string>> rows;
  bool loaded = false;
  idx_t offset = 0;

  [[nodiscard]] idx_t MaxThreads() const override { return 1; }
};

unique_ptr<GlobalTableFunctionState> LanceIndexExplainInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceIndexExplainState>();
}

void LanceIndexExplainExecute(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<LanceIndexExplainState>();
  if (!state.loaded) {
    const auto& bind_data = data.bind_data->Cast<LanceIndexApplyBindData>();
    const ResolvedServerlessIndexTarget resolved = ResolveServerlessIndexTarget(context, bind_data);
    const ServerlessIndexPlanBuild build = BuildServerlessIndexPlan(
        context, bind_data, resolved.table, resolved.table_row, resolved.snapshot_tsn);
    state.loaded = true;
    if (build.no_op) {
      state.rows.emplace_back("stage_dag", "stage_dag\n(no-op: index already exists)");
    } else {
      state.rows = ::hyleon::dag::RenderDistributedPlan(build.plan);
      if (bind_data.explain_analyze) {
        if (::hyleon::dag::HasPlanSubmitter()) {
          const auto submitted = ::hyleon::dag::SubmitPlan(build.request);
          if (!submitted.ok) {
            if (submitted.error_sqlstate == "40001") {
              throw SerializationException(
                  "Index \"%s\" changed concurrently: retry CREATE INDEX: %s",
                  bind_data.index_name.c_str(), submitted.error_message.c_str());
            }
            throw IOException("EXPLAIN ANALYZE CREATE INDEX failed: %s",
                              submitted.error_message.c_str());
          }
          for (const auto& row : submitted.runtime_rows) state.rows.push_back(row);
          LanceInvalidateDatasetCacheForTable(context, *resolved.table);
          try {
            if (context.transaction.IsAutoCommit()) {
              LanceRefreshAutoCommitSnapshot(context, resolved.table->catalog,
                                            *resolved.table->RegistryStore());
            }
          } catch (...) {
          }
        } else {
          string mode;
          string target;
          string metrics;
          ExecuteIndexApply(context, bind_data, {}, mode, target, metrics);
          state.rows.emplace_back("actual_mode", mode);
          state.rows.emplace_back("actual_target", target);
          state.rows.emplace_back("actual_metrics", metrics);
        }
      }
    }
  }
  if (state.offset >= state.rows.size()) {
    output.SetChildCardinality(0);
    return;
  }
  const idx_t count =
      std::min<idx_t>(state.rows.size() - state.offset, static_cast<idx_t>(STANDARD_VECTOR_SIZE));
  output.SetChildCardinality(count);
  for (idx_t row = 0; row < count; ++row) {
    output.data[0].SetValue(row, Value(state.rows[state.offset + row].first));
    output.data[1].SetValue(row, Value(state.rows[state.offset + row].second));
  }
  state.offset += count;
}


OperatorFinalizeResultType LanceIndexApplyFinal(ExecutionContext& context, TableFunctionInput& data,
                                                DataChunk& output) {
  auto& state = data.global_state->Cast<LanceIndexApplyState>();
  if (state.executed) {
    output.SetChildCardinality(0);
    return OperatorFinalizeResultType::FINISHED;
  }
  state.executed = true;
  const auto& bind_data = data.bind_data->Cast<LanceIndexApplyBindData>();
  if (state.fragment_ids.size() > 1) {
    vector<uint64_t> sorted = state.fragment_ids;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    state.fragment_ids = std::move(sorted);
  }
  ExecuteIndexApply(context.client, bind_data, state.fragment_ids, state.mode, state.target,
                    state.metrics);
  output.data[0].Append(Value(state.mode));
  output.data[1].Append(Value(state.target));
  output.data[2].Append(Value(state.metrics));
  output.SetChildCardinality(1);
  return OperatorFinalizeResultType::FINISHED;
}

}

TableFunction LanceIndexApplyTableFunction() {
  auto function = TableFunction(
      "__lance_apply_index_change",
      {LogicalType::TABLE, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
       LogicalType::BOOLEAN},
      nullptr, nullptr, LanceIndexApplyInitGlobal);
  function.in_out_function = LanceIndexApplyInOut;
  function.in_out_function_final = LanceIndexApplyFinal;
  function.projection_pushdown = false;
  function.parallelism = TableFunctionParallelism::FORCE_SINGLE_THREADED;
  return function;
}

namespace {

unique_ptr<LogicalOperator> LanceIndexCreatePlanBindOperator(ClientContext& context,
                                                             TableFunctionBindInput& input,
                                                             TableIndex bind_index,
                                                             vector<Identifier>& return_names) {
  auto* info = input.info ? dynamic_cast<LanceIndexPlanInfo*>(input.info.get()) : nullptr;
  vector<LogicalType> return_types;
  auto bind_data = BindLanceIndexApply(context, input.inputs, return_types, return_names);
  const bool explain = info != nullptr && info->explain;
  if (explain) {
    bind_data->explain = true;
    bind_data->explain_analyze = info->explain_analyze;
    return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
    return_names = {Identifier("explain_key"), Identifier("explain_value")};
    auto function = LanceIndexExplainTableFunction();
    auto get = make_uniq<LogicalGet>(bind_index, BoundTableFunction(function),
                                     std::move(bind_data), std::move(return_types),
                                     return_names);
    get->parameters = input.inputs;
    get->named_parameters = input.named_parameters;
    for (idx_t i = 0; i < get->returned_types.size(); i++) {
      get->AddColumnId(i);
    }
    return get;
  }

  unique_ptr<SelectStatement> statement;
  if (info != nullptr && info->fragment_query) {
    auto copied = unique_ptr_cast<SQLStatement, SelectStatement>(info->fragment_query->Copy());
    auto combined = make_uniq<SetOperationNode>();
    combined->setop_type = SetOperationType::UNION;
    combined->setop_all = true;
    combined->children.push_back(std::move(copied->node));
    auto sentinel = make_uniq<SelectNode>();
    sentinel->from_table = make_uniq<EmptyTableRef>();
    sentinel->select_list.push_back(
        ConstantExpression::Integer(std::numeric_limits<int64_t>::min()));
    combined->children.push_back(std::move(sentinel));
    copied->node = std::move(combined);
    statement = std::move(copied);
  } else {
    Parser parser(context);
    parser.ParseQuery("SELECT CAST(NULL AS BIGINT)");
    if (parser.statements.size() != 1) {
      throw InternalException("could not build empty fragment subquery");
    }
    statement = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
  }
  auto binder = Binder::CreateBinder(context, input.binder.get());
  auto child = binder->Bind(*statement->node);
  if (child.types.size() != 1 || !child.types[0].IsIntegral()) {
    throw BinderException("FROM clause must return exactly one integer fragment_id column");
  }
  auto function = LanceIndexApplyTableFunction();
  auto get = make_uniq<LogicalGet>(bind_index, BoundTableFunction(function), std::move(bind_data),
                                   std::move(return_types), return_names);
  get->parameters = input.inputs;
  get->named_parameters = input.named_parameters;
  get->input_table_types = child.types;
  get->input_table_names = child.names;
  for (idx_t i = 0; i < get->returned_types.size(); i++) {
    get->AddColumnId(i);
  }
  get->children.push_back(std::move(child.plan));
  return get;
}


}

TableFunction LanceIndexCreatePlanTableFunction() {
  auto function = TableFunction(
      "__lance_create_index_plan",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN},
      nullptr, nullptr);
  function.bind_operator = LanceIndexCreatePlanBindOperator;
  return function;
}

TableFunction LanceIndexExplainTableFunction() {
  auto function = TableFunction(
      "__lance_explain_index",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN},
      LanceIndexExplainExecute, nullptr, LanceIndexExplainInit);
  function.projection_pushdown = false;
  function.parallelism = TableFunctionParallelism::FORCE_SINGLE_THREADED;
  return function;
}

}
