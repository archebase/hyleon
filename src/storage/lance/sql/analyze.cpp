#include "duckdb/hyleon/storage/lance/sql/analyze.hpp"

#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "hyleon/common/text/string_util.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::sql {

using ::hyleon::metadata::CatalogInfo;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::SchemaInfo;
using ::hyleon::metadata::StatisticsInfo;
using ::hyleon::metadata::TableInfo;

struct ResolvedTableName {
  Identifier catalog;
  Identifier schema;
  Identifier table;

  [[nodiscard]] string Text() const {
    return LanceQualifiedNameText(QualifiedName(catalog, schema, table));
  }
};

ResolvedTableName NameOfEntry(CatalogEntry& entry) {
  return ResolvedTableName{entry.ParentCatalog().GetName(), entry.ParentSchema().name, entry.name};
}

ResolvedTableName ResolveTableName(ClientContext& context, const QualifiedName& name) {
  CatalogEntryRetriever retriever(context);
  const auto qualified = LanceQualifyTableName(context, Binder::BindTableName(retriever, name));
  return ResolvedTableName{qualified.Catalog(), qualified.Schema(), qualified.Name()};
}

LanceTableEntry& RequireLanceTable(ClientContext& context, const ResolvedTableName& name,
                                   const char* statement) {
  auto& catalog = Catalog::GetCatalog(context, name.catalog);
  auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, name.schema, name.table,
                                OnEntryNotFound::THROW_EXCEPTION);
  auto* lance_table = TryAsLanceTableEntry(*entry);
  if (lance_table == nullptr) {
    throw InvalidInputException("%s: %s is not a Lance table", statement, name.Text());
  }
  return *lance_table;
}

LanceDatasetHandle OpenDataset(ClientContext& context, const LanceTableEntry& table) {
  string display_uri;
  LanceDatasetHandle dataset = LanceOpenTableDataset(context, table, display_uri);
  if (!dataset) {
    throw IOException("Cannot open the Lance dataset %s%s", display_uri, LanceFormatErrorSuffix());
  }
  return dataset;
}

struct DatasetSummary {
  int64_t row_count = 0;
  int64_t dataset_version = 0;
  int64_t fragment_count = 0;
  int64_t disk_bytes = 0;
};

DatasetSummary SummarizeDataset(ClientContext& context, void* dataset, const string& display_uri) {
  const auto fail = [&](const char* what) {
    throw IOException("Cannot read the %s of the Lance dataset %s%s", what, display_uri,
                      LanceFormatErrorSuffix());
  };

  DatasetSummary summary;
  summary.dataset_version = lance_dataset_version(dataset);
  if (summary.dataset_version < 0) {
    fail("version");
  }
  if (LanceDatasetMemWalEnabled(dataset)) {
    summary.row_count = lance_dataset_mem_wal_count_rows(dataset);
    if (summary.row_count < 0) {
      fail("row count");
    }
    summary.fragment_count = lance_dataset_mem_wal_fragment_count(dataset);
    if (summary.fragment_count < 0) {
      fail("fragment count");
    }
  } else {
    summary.row_count = lance_dataset_count_rows(dataset);
    if (summary.row_count < 0) {
      fail("row count");
    }
    size_t fragment_count = 0;
    auto* fragments = lance_dataset_list_fragment_stats(dataset, &fragment_count);
    if (fragments == nullptr) {
      fail("fragment sizes");
    }
    lance_free_fragment_stats_list(fragments, fragment_count);
    summary.fragment_count = NumericCast<int64_t>(fragment_count);
  }
  summary.disk_bytes = LanceLocationTotalSize(context, display_uri);
  return summary;
}

CatalogInfo RequireRegisteredCatalog(MetadataStore& store, const Identifier& catalog_name) {
  CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name.GetIdentifierName(), catalog)) {
    throw CatalogException("Catalog \"%s\" is not registered in the metadata store",
                           catalog_name.GetIdentifierName());
  }
  return catalog;
}

SchemaInfo RegisteredSchema(MetadataStore& store, int64_t catalog_id, const string& name) {
  SchemaInfo schema;
  if (!store.GetSchema(catalog_id, name, schema)) {
    throw CatalogException("Schema \"%s\" is not registered in the metadata store", name);
  }
  return schema;
}

TableInfo RegisteredTableForAnalyze(MetadataStore& store, int64_t schema_id, const string& name,
                                    const string& snapshot_id) {
  TableInfo table;
  if (!store.GetTable(schema_id, name, table)) {
    throw CatalogException("Table \"%s\" is not registered in the metadata store", name);
  }
  if (table.snapshot_id != snapshot_id) {
    ::hyleon::metadata::RequireChanged(
        store.UpdateTableSnapshot(table.id, snapshot_id, table.version),
        ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Update, "table", name});
  }
  table.snapshot_id = snapshot_id;
  return table;
}

constexpr column_t kAnalyzeCatalogColumn = 0;
constexpr column_t kAnalyzeSchemaColumn = 1;
constexpr column_t kAnalyzeTableColumn = 2;
constexpr column_t kAnalyzeRowCountColumn = 3;
constexpr column_t kAnalyzeFragmentCountColumn = 4;
constexpr column_t kAnalyzeDiskBytesColumn = 5;
constexpr column_t kAnalyzeSnapshotIdColumn = 6;

struct HyleonAnalyzeParseData final : public ParserExtensionParseData {
  QualifiedName table;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto copy = make_uniq<HyleonAnalyzeParseData>();
    copy->table = table;
    return copy;
  }

  [[nodiscard]] string ToString() const override {
    return "ANALYZE TABLE " + table.ToString();
  }
};

struct AnalyzeTableBindData final : public TableFunctionData {
  ResolvedTableName target;
};

struct AnalyzeTableGlobalState final : public GlobalTableFunctionState {
  bool finished = false;
};

unique_ptr<FunctionData> AnalyzeTableBind([[maybe_unused]] ClientContext& context,
                                          TableFunctionBindInput& input,
                                          vector<LogicalType>& return_types,
                                          vector<Identifier>& names) {
  auto bind_data = make_uniq<AnalyzeTableBindData>();
  bind_data->target =
      ResolvedTableName{Identifier(duckdb::hyleon::extension::ArgumentString(input, 0, "bind")),
                        Identifier(duckdb::hyleon::extension::ArgumentString(input, 1, "bind")),
                        Identifier(duckdb::hyleon::extension::ArgumentString(input, 2, "bind"))};
  return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
                  LogicalType::VARCHAR};
  names = {Identifier("catalog"),    Identifier("schema"),         Identifier("table"),
           Identifier("row_count"),  Identifier("fragment_count"), Identifier("disk_bytes"),
           Identifier("snapshot_id")};
  return bind_data;
}

unique_ptr<GlobalTableFunctionState> AnalyzeTableInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<AnalyzeTableGlobalState>();
}

void AnalyzeTableExecute(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<AnalyzeTableGlobalState>();
  if (state.finished) {
    output.SetChildCardinality(0);
    return;
  }
  CheckLanceStatementIsAutoCommit(context);
  state.finished = true;

  const auto& bind_data = data.bind_data->Cast<AnalyzeTableBindData>();
  auto& lance_table = RequireLanceTable(context, bind_data.target, "ANALYZE TABLE");
  const auto name = NameOfEntry(lance_table);
  lance_table.CheckCatalogWritable("ANALYZE TABLE");
  RequireLanceTableOwner(context, lance_table.RegistryTableId(), name.catalog.GetIdentifierName(),
                         name.schema.GetIdentifierName(), name.table.GetIdentifierName(),
                         "ANALYZE TABLE");

  auto dataset = OpenDataset(context, lance_table);
  const auto summary = SummarizeDataset(context, dataset.Handle(), dataset.DisplayUri());
  const auto snapshot_id = ::hyleon::common::text::LanceSnapshotId(summary.dataset_version);

  auto& store = GetMetadataStore(context);
  const auto catalog = RequireRegisteredCatalog(store, name.catalog);
  const auto schema = RegisteredSchema(store, catalog.id, name.schema.GetIdentifierName());
  const auto table =
      RegisteredTableForAnalyze(store, schema.id, name.table.GetIdentifierName(), snapshot_id);

  StatisticsInfo statistics;
  statistics.table_id = table.id;
  statistics.snapshot_id = snapshot_id;
  statistics.row_count = summary.row_count;
  statistics.columns_json = "[]";
  store.UpsertStatistics(statistics, 1);

  output.SetChildCardinality(1);
  output.data[kAnalyzeCatalogColumn].SetValue(0, Value(name.catalog.GetIdentifierName()));
  output.data[kAnalyzeSchemaColumn].SetValue(0, Value(name.schema.GetIdentifierName()));
  output.data[kAnalyzeTableColumn].SetValue(0, Value(name.table.GetIdentifierName()));
  output.data[kAnalyzeRowCountColumn].SetValue(0, Value::BIGINT(summary.row_count));
  output.data[kAnalyzeFragmentCountColumn].SetValue(0, Value::BIGINT(summary.fragment_count));
  output.data[kAnalyzeDiskBytesColumn].SetValue(0, Value::BIGINT(summary.disk_bytes));
  output.data[kAnalyzeSnapshotIdColumn].SetValue(0, Value(snapshot_id));
}

TableFunction HyleonInternalAnalyzeTableFunction() {
  return TableFunction("__hyleon_analyze_table",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                       AnalyzeTableExecute, AnalyzeTableBind, AnalyzeTableInit);
}

ParserExtensionPlanResult HyleonAnalyzePlan([[maybe_unused]] ParserExtensionInfo* info,
                                            ClientContext& context,
                                            unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<HyleonAnalyzeParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("HyleonAnalyzePlan received unexpected parse data");
  }

  const auto target = ResolveTableName(context, parse_data->table);

  ParserExtensionPlanResult result;
  result.function = HyleonInternalAnalyzeTableFunction();
  result.parameters = {Value(target.catalog.GetIdentifierName()),
                       Value(target.schema.GetIdentifierName()),
                       Value(target.table.GetIdentifierName())};
  result.return_type = StatementReturnType::QUERY_RESULT;
  return result;
}

void InitializeHyleonAnalyzePlan() {
  duckdb::hyleon::extension::InstallStatementParserExtension(
      duckdb::hyleon::extension::StatementParserExtension(HyleonAnalyzePlan), HyleonAnalyzePlan);
}

namespace {

ParserExtension HyleonAnalyzeParserExtension() {
  return duckdb::hyleon::extension::StatementParserExtension(HyleonAnalyzePlan);
}

}

namespace {

arena_ptr<TransformResultValue> FinalizeHyleonAnalyzeTable(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonAnalyzeParseData>();
  data->table = transformer.Transform<QualifiedName>(list.GetChild(2));
  return HyleonExtensionStatementResult(transformer, HyleonAnalyzeParserExtension(),
                                        std::move(data));
}

}

vector<GrammarChange> HyleonAnalyzeGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(
      GrammarChange::AddRule("HyleonAnalyzeTableStatement <- 'ANALYZE' 'TABLE' QualifiedName",
                             StartHyleonRule<FinalizeHyleonAnalyzeTable>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonAnalyzeTableStatement"));
  return changes;
}

}

namespace hyleon::common::detail {

vector<GrammarChange> HyleonAnalyzeGrammarChanges() {
  return ::duckdb::hyleon::storage::lance::sql::HyleonAnalyzeGrammarChanges();
}

}
