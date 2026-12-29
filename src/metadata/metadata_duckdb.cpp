#include "metadata/metadata_store.hpp"
#include "metadata_internal.hpp"
#include "metadata_shared.hpp"
#include "metadata_sql.hpp"

#include "hyleon/env.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/db_instance_cache.hpp"
#include "pgwire/errors.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/unique_ptr.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/main/prepared_statement.hpp>
#include <duckdb/main/query_result.hpp>
#include <duckdb/main/result_format.hpp>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::metadata {

namespace {

duckdb::DBInstanceCache& MetadataInstanceCache() {
  static duckdb::DBInstanceCache cache;
  return cache;
}

std::mutex& MetadataOpenMutex() {
  static std::mutex mutex;
  return mutex;
}

duckdb::shared_ptr<duckdb::DuckDB> OpenMetadataDatabase(const std::string& path) {
  duckdb::DBConfig config;
  config.options.maximum_threads = 1;
  config.options.async_threads = 1;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  try {
    std::lock_guard<std::mutex> const guard(MetadataOpenMutex());
    database = MetadataInstanceCache().GetOrCreateInstance(path, config);
  } catch (const std::exception& error) {
    throw MetadataError(OpenMetadataDatabaseFailure(path, error.what()));
  } catch (...) {
    throw MetadataError(OpenMetadataDatabaseFailure(
        path, pgwire::DescribeCaughtException("the engine gave no reason").message));
  }
  if (database == nullptr) {
    throw MetadataError("metadata: cannot open the DuckDB metadata database '" + path + "'");
  }
  return database;
}

class DuckConnection;

struct ConnectionSlot {
  [[nodiscard]] DuckConnection& Get() const {
    return *handle;
  }
  std::unique_ptr<DuckConnection> handle;
};

class DuckStatement {
public:
  DuckStatement(ConnectionSlot& owner, const char* statement_text);

  DuckStatement(const DuckStatement&) = delete;
  DuckStatement& operator=(const DuckStatement&) = delete;
  DuckStatement(DuckStatement&&) = default;
  DuckStatement& operator=(DuckStatement&&) = delete;
  ~DuckStatement();

  void BindText(int64_t index, const std::string& value);
  void BindInt64(int64_t index, int64_t value);
  void BindBoolean(int64_t index, bool value);
  void BindInt64List(int64_t index, const std::vector<int64_t>& values);

  bool Run();
  [[nodiscard]] int64_t Rows() const;
  std::string TextAt(int64_t row, int64_t column);
  int64_t Int64At(int64_t row, int64_t column, std::string_view where = "a read result");
  bool BooleanAt(int64_t row, int64_t column, std::string_view where = "a read result");
  bool ChangedRow(std::string_view statement = "the statement");
  bool IsDuplicate();
  std::string Error();
  hyleon::pgwire::FailureReport ErrorReport();
  void Release();

private:
  void Prepare();
  void Bind(int64_t index, duckdb::Value value);
  duckdb::Value ValueAt(int64_t row, int64_t column);

  DuckConnection* owner_;
  std::string statement_text_;
  duckdb::vector<duckdb::Value> values_;
  duckdb::unique_ptr<duckdb::QueryResult> result_;
};

class DuckConnection {
public:
  explicit DuckConnection(duckdb::DuckDB& database)
      : handle_(std::make_unique<duckdb::Connection>(database)) {}

  DuckConnection(DuckConnection&& other) noexcept = default;
  DuckConnection& operator=(DuckConnection&& other) noexcept = default;
  ~DuckConnection() = default;

  DuckConnection(const DuckConnection&) = delete;
  DuckConnection& operator=(const DuckConnection&) = delete;

  duckdb::Connection& Raw() {
    return *handle_;
  }

  duckdb::unique_ptr<duckdb::PreparedStatement>& PreparedFor(const std::string& statement_text) {
    const auto found = prepared_.find(statement_text);
    if (found != prepared_.end()) {
      return found->second;
    }
    NoteStatementPrepared();
    auto handle = handle_->Prepare(statement_text);
    auto& slot = prepared_[statement_text];
    slot = std::move(handle);
    return slot;
  }

  bool& Executed(const std::string& statement_text) {
    return executed_[statement_text];
  }

  void Replace(std::unique_ptr<duckdb::Connection> rebuilt) {
    prepared_.clear();
    executed_.clear();
    handle_ = std::move(rebuilt);
  }

  [[nodiscard]] static bool KeepResult();

private:
  std::unique_ptr<duckdb::Connection> handle_;
  std::map<std::string, duckdb::unique_ptr<duckdb::PreparedStatement>> prepared_;
  std::map<std::string, bool> executed_;
};

bool DuckConnection::KeepResult() {
  static const bool keep = [] {
    const auto configured = hyleon::env::Read(kMetadataKeepResultVariable);
    return !configured.has_value() || *configured != "0";
  }();
  return keep;
}

DuckStatement::DuckStatement(ConnectionSlot& owner, const char* statement_text)
    : owner_(&owner.Get()), statement_text_(statement_text) {
  Prepare();
}

DuckStatement::~DuckStatement() = default;

void DuckStatement::Prepare() {
  auto& handle = owner_->PreparedFor(statement_text_);
  if (hyleon::pgwire::Failed(handle.get())) {
    throw MetadataError("metadata: cannot prepare statement: " + Error());
  }
}

void DuckStatement::BindText(int64_t index, const std::string& value) {
  Bind(index, duckdb::Value(value));
}

void DuckStatement::BindInt64(int64_t index, int64_t value) {
  Bind(index, duckdb::Value::BIGINT(value));
}

void DuckStatement::BindBoolean(int64_t index, bool value) {
  Bind(index, duckdb::Value::BOOLEAN(value));
}

void DuckStatement::BindInt64List(int64_t index, const std::vector<int64_t>& values) {
  duckdb::vector<duckdb::Value> items;
  items.reserve(values.size());
  for (const int64_t value : values) {
    items.push_back(duckdb::Value::BIGINT(value));
  }
  Bind(index, duckdb::Value::LIST(duckdb::LogicalType::BIGINT, std::move(items)));
}

bool DuckStatement::Run() {
  Release();
  auto& handle = owner_->PreparedFor(statement_text_);
  NoteStatementExecuted(owner_->Executed(statement_text_));
  if (handle->HasError()) {
    return false;
  }
  owner_->Executed(statement_text_) = true;
  result_ = handle->Execute(values_);
  return result_ != nullptr && !result_->HasError();
}

int64_t DuckStatement::Rows() const {
  return result_ == nullptr ? 0 : static_cast<int64_t>(result_->RowCount());
}

std::string DuckStatement::TextAt(int64_t row, int64_t column) {
  const duckdb::Value value = ValueAt(row, column);
  return value.IsNull() ? std::string() : value.ToString();
}

int64_t DuckStatement::Int64At(int64_t row, int64_t column, std::string_view where) {
  try {
    return ValueAt(row, column).GetValue<int64_t>();
  } catch (const std::exception& error) {
    throw MetadataError("metadata: " + std::string(where) +
                        " holds a value that is not an integer: " + error.what());
  }
}

bool DuckStatement::BooleanAt(int64_t row, int64_t column, std::string_view where) {
  try {
    return ValueAt(row, column).GetValue<bool>();
  } catch (const std::exception& error) {
    throw MetadataError("metadata: " + std::string(where) +
                        " holds a value that is not a boolean: " + error.what());
  }
}

bool DuckStatement::ChangedRow(std::string_view statement) {
  if (result_ == nullptr ||
      result_->GetStatementProperties().return_type != duckdb::StatementReturnType::CHANGED_ROWS ||
      result_->ColumnCount() == 0 || result_->RowCount() == 0) {
    return false;
  }
  return Int64At(0, 0, "the changed row count of " + std::string(statement)) > 0;
}

bool DuckStatement::IsDuplicate() {
  if (result_ == nullptr || result_->GetErrorType() != duckdb::ExceptionType::CONSTRAINT) {
    return false;
  }
  return IsUniqueConstraintViolation(Error());
}

std::string DuckStatement::Error() {
  return ErrorReport().message;
}

hyleon::pgwire::FailureReport DuckStatement::ErrorReport() {
  auto& handle = owner_->PreparedFor(statement_text_);
  if (hyleon::pgwire::Failed(handle.get())) {
    return hyleon::pgwire::DescribeFailure(handle.get());
  }
  if (hyleon::pgwire::Failed(result_.get())) {
    return hyleon::pgwire::DescribeFailure(result_.get());
  }
  return hyleon::pgwire::DescribeFailure("the engine reported no error detail");
}

void DuckStatement::Release() {
  if (!DuckConnection::KeepResult()) {
    result_.reset();
  }
}

void DuckStatement::Bind(int64_t index, duckdb::Value value) {
  const auto position = static_cast<std::size_t>(index - 1);
  if (values_.size() <= position) {
    values_.resize(position + 1);
  }
  values_[position] = std::move(value);
}

duckdb::Value DuckStatement::ValueAt(int64_t row, int64_t column) {
  return result_->Collection<duckdb::ChunkFormat>().GetValue(column, row);
}

class DuckdbMetadataStore final : public MetadataStoreDelegates<DuckdbMetadataStore> {
public:
  explicit DuckdbMetadataStore(const MetadataConfig& config) {
    if (config.path.empty()) {
      throw MetadataError(
          "metadata: the duckdb backend needs an absolute path to its registry file; there is "
          "no default, because a default would land in the working directory of whichever "
          "process opened it first");
    }
    if (!std::filesystem::path(config.path).is_absolute()) {
      throw MetadataError("metadata: the duckdb registry path '" + config.path +
                          "' is not absolute; a relative path resolves against the working "
                          "directory of the process");
    }
    database_ = OpenMetadataDatabase(config.path);
    slot_.handle = std::make_unique<DuckConnection>(*database_);
  }

  void BeginSessionTransaction() {
    if (session_transaction_) {
      throw MetadataError("metadata: a session transaction is already active");
    }
    const auto lease = Acquire();
    Execute(TransactionBeginStatement());
    session_transaction_ = true;
  }

  void CommitSessionTransaction() {
    if (!session_transaction_) {
      return;
    }
    const auto lease = Acquire();
    std::string failure;
    if (!TryExecuteCommit(failure)) {
      session_transaction_ = false;
      const pgwire::FailureReport cleanup = CleanupTransaction();
      const pgwire::FailureReport merged = MergeTransactionFailure(
          pgwire::FailureReport{"metadata: cannot commit the session transaction: " + failure,
                                std::string(TransactionFailureSqlstate(failure))},
          kDuckdbTransactionName, cleanup, cleanup.sqlstate);
      throw MetadataError(merged.message, merged.sqlstate);
    }
    session_transaction_ = false;
  }

  void RollbackSessionTransaction() {
    if (!session_transaction_) {
      return;
    }
    const auto lease = Acquire();
    session_transaction_ = false;
    const pgwire::FailureReport cleanup = CleanupTransaction();
    if (!cleanup.message.empty()) {
      throw MetadataError(cleanup.message, cleanup.sqlstate);
    }
  }

  [[nodiscard]] bool InSessionTransaction() const {
    return session_transaction_;
  }

  int64_t Initialize() override {
    const auto lease = Acquire();
    auto read_registry = [this]() {
      return ReadMetadataRegistryState(
          [this](const char* statement_text) { return CountRows(statement_text); },
          [this] {
            DuckStatement version(Slot(), sql::kSelectMetadataVersion);
            Require(version, "read the metadata schema version");
            return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                       : version.Int64At(0, 0, "the metadata schema version");
          });
    };
    MetadataRegistryState registry = read_registry();
    ReadLegacyMetadataRegistryState(
        registry, [this](const char* statement_text) { return CountRows(statement_text); },
        [this] {
          DuckStatement version(Slot(), sql::kSelectLegacyMetadataVersion);
          Require(version, "read the legacy metadata schema version");
          return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                     : version.Int64At(0, 0, "the legacy metadata schema version");
        });
    CheckMetadataRegistryVersion(registry);
    if (registry.legacy_table_count > 0) {
      auto table_exists = [this](const char* table) {
        const std::string statement =
            "SELECT count(*) FROM information_schema.tables WHERE table_name = '" +
            std::string(table) +
            "' AND table_catalog = current_database() AND table_schema = current_schema()";
        return CountRows(statement.c_str()) > 0;
      };
      auto sequence_exists = [this](const char* sequence) {
        const std::string statement =
            "SELECT count(*) FROM duckdb_sequences() WHERE sequence_name = '" +
            std::string(sequence) +
            "' AND database_name = current_database() AND schema_name = current_schema()";
        return CountRows(statement.c_str()) > 0;
      };
      RunMetadataTransaction(*this, [&] {
        auto rename_sequence = [&](const char* old_name, const char* new_name) {
          if (sequence_exists(new_name)) {
            return;
          }
          const std::string next_value_statement =
              "SELECT CASE WHEN last_value IS NULL THEN start_value "
              "ELSE last_value + increment_by END FROM duckdb_sequences() WHERE sequence_name = '" +
              std::string(old_name) +
              "' AND database_name = current_database() AND schema_name = current_schema()";
          DuckStatement next_value(Slot(), next_value_statement.c_str());
          Require(next_value, "read the next metadata sequence value");
          if (next_value.Rows() == 0) {
            return;
          }
          const auto start = next_value.Int64At(0, 0, "the next metadata sequence value");
          Execute("CREATE SEQUENCE " + std::string(new_name) + " START " + std::to_string(start));
        };
        RenameLegacyMetadataTablesAndSequences(
            [this](const std::string& statement) { Execute(statement); }, table_exists,
            sequence_exists, rename_sequence);
        for (const auto& rename : kMetadataSequenceRenames) {
          if (table_exists(rename.table) && sequence_exists(rename.new_name)) {
            Execute("ALTER TABLE " + std::string(rename.table) + " ALTER COLUMN " +
                    std::string(rename.column) + " SET DEFAULT nextval('" +
                    std::string(rename.new_name) + "')");
          }
        }
        for (const auto& rename : kMetadataSequenceRenames) {
          if (sequence_exists(rename.old_name) && sequence_exists(rename.new_name)) {
            Execute("DROP SEQUENCE " + std::string(rename.old_name));
          }
        }
      });
      registry = read_registry();
    }
    const int64_t previous_version = registry.recorded_version;
    Execute(MetadataSchemaDdl(MetadataBackend::Duckdb));
    if (registry.recorded_version != kNoMetadataSchemaVersion &&
        registry.recorded_version < kMetadataSchemaVersion) {
      RunMetadataColumnMigrations(
          [this](const char* table, const char* column) { return ColumnPresent(table, column); },
          [this](const std::string& statement) { Execute(statement); });
    }
    if (registry.recorded_version == kNoMetadataSchemaVersion) {
      DuckStatement insert(Slot(), sql::kInsertMetadataVersion);
      insert.BindInt64(1, kMetadataSchemaVersion);
      insert.BindText(2, NowIso8601());
      Require(insert, "record the metadata schema version");
    } else if (registry.recorded_version < kMetadataSchemaVersion) {
      DuckStatement migrate(Slot(), sql::kUpdateMetadataVersion);
      migrate.BindInt64(1, kMetadataSchemaVersion);
      migrate.BindText(2, NowIso8601());
      Require(migrate, "migrate the metadata schema version");
    }
    Execute(sql::kSeedIndexVersions);
    return previous_version;
  }

  std::vector<CatalogInfo> ListCatalogs() override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListCatalogs);
    Require(statement, "list catalogs");
    return ReadCatalogRows(statement);
  }

  std::vector<CatalogInfo> ListAllCatalogs() override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListAllCatalogs);
    Require(statement, "list all catalogs");
    return ReadCatalogRows(statement);
  }

  CatalogTree ListCatalogTrees(bool include_dropped_catalogs,
                               bool include_dropped_tables) override {
    const auto lease = Acquire();
    CatalogTree tree;
    {
      DuckStatement statement(
          Slot(), include_dropped_catalogs ? sql::kListAllCatalogs : sql::kListCatalogs);
      Require(statement, include_dropped_catalogs ? "list all catalogs" : "list catalogs");
      tree.catalogs = ReadCatalogRows(statement);
    }
    if (tree.catalogs.empty()) {
      return tree;
    }
    std::vector<int64_t> catalog_ids;
    catalog_ids.reserve(tree.catalogs.size());
    for (const auto& catalog : tree.catalogs) {
      catalog_ids.push_back(catalog.id);
    }
    {
      DuckStatement statement(Slot(), sql::kListLiveSchemasOfCatalogs);
      statement.BindInt64List(1, catalog_ids);
      Require(statement, "list schemas");
      tree.schemas = ReadSchemaRows(statement);
    }
    {
      DuckStatement statement(Slot(), include_dropped_tables ? sql::kListDroppedTablesOfCatalogs
                                                             : sql::kListLiveTablesOfCatalogs);
      statement.BindInt64List(1, catalog_ids);
      Require(statement, include_dropped_tables ? "list dropped tables" : "list tables");
      tree.tables = ReadTableRows(statement);
    }
    return tree;
  }

  bool GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetCatalogById);
    statement.BindInt64(1, catalog_id);
    Require(statement, "read catalog by id");
    return ReadSingleCatalogRow(statement, catalog);
  }

  bool GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetDeletedCatalog);
    statement.BindText(1, name);
    Require(statement, "read dropped catalog");
    return ReadSingleCatalogRow(statement, catalog);
  }

  bool GetSchemaById(int64_t schema_id, SchemaInfo& schema) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetSchemaById);
    statement.BindInt64(1, schema_id);
    Require(statement, "read schema by id");
    return ReadSingleSchemaRow(statement, schema);
  }

  std::vector<SchemaInfo> ListSchemas(int64_t catalog_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListSchemas);
    statement.BindInt64(1, catalog_id);
    Require(statement, "list schemas");
    return ReadSchemaRows(statement);
  }

  std::vector<SchemaInfo> ListDroppedSchemas(int64_t catalog_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListDroppedSchemas);
    statement.BindInt64(1, catalog_id);
    Require(statement, "list dropped schemas");
    return ReadSchemaRows(statement);
  }

  bool GetDeletedSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetDeletedSchema);
    statement.BindInt64(1, catalog_id);
    statement.BindText(2, name);
    Require(statement, "read dropped schema");
    return ReadSingleSchemaRow(statement, schema);
  }

  bool GetDeletedTable(int64_t schema_id, const std::string& name, TableInfo& table) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetDeletedTable);
    statement.BindInt64(1, schema_id);
    statement.BindText(2, name);
    Require(statement, "read dropped table");
    return ReadSingleTableRow(statement, table);
  }

  bool GetTableById(int64_t table_id, TableInfo& table) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetTableById);
    statement.BindInt64(1, table_id);
    Require(statement, "read table by id");
    return ReadSingleTableRow(statement, table);
  }

  std::vector<TableInfo> ListTables(int64_t schema_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListTables);
    statement.BindInt64(1, schema_id);
    Require(statement, "list tables");
    return ReadTableRows(statement);
  }

  std::vector<TableInfo> ListDroppedTables(int64_t schema_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListDroppedTables);
    statement.BindInt64(1, schema_id);
    Require(statement, "list dropped tables");
    return ReadTableRows(statement);
  }

  bool GetPartitionSpec(int64_t table_id, PartitionSpecInfo& result) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetPartitionSpec);
    statement.BindInt64(1, table_id);
    Require(statement, "read partition specification");
    return ReadSinglePartitionSpecRow(statement, result);
  }

  std::vector<PartitionInfo> ListPartitions(int64_t table_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListPartitions);
    statement.BindInt64(1, table_id);
    Require(statement, "list partitions");
    return ReadPartitionRows(statement);
  }

  bool GetPartition(int64_t table_id, const std::string& name, PartitionInfo& result) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetPartition);
    statement.BindInt64(1, table_id);
    statement.BindText(2, name);
    Require(statement, "read partition");
    return ReadSinglePartitionRow(statement, result);
  }

  std::vector<StatisticsInfo> ListStatistics(int64_t table_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListStatistics);
    statement.BindInt64(1, table_id);
    Require(statement, "list statistics");
    return ReadStatisticsRows(statement);
  }

  bool GetIndexById(int64_t index_id, IndexInfo& index) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetIndexById);
    statement.BindInt64(1, index_id);
    Require(statement, "read index by id");
    return ReadSingleIndexRow(statement, index);
  }

  bool GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn,
                          IndexInfo& index) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetIndexAtSnapshot);
    statement.BindText(1, name);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "read index at snapshot");
    return ReadSingleIndexRow(statement, index);
  }

  bool GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn, IndexInfo& index) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kGetIndexByIdAtSnapshot);
    statement.BindInt64(1, index_id);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "read index by id at snapshot");
    return ReadSingleIndexRow(statement, index);
  }

  std::vector<IndexInfo> ListIndexes(int64_t table_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListIndexes);
    statement.BindInt64(1, table_id);
    Require(statement, "list indexes");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListIndexesAtSnapshot(int64_t table_id, int64_t snapshot_tsn) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListIndexesAtSnapshot);
    statement.BindInt64(1, table_id);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "list indexes at snapshot");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListIndexesForTable(int64_t table_id, bool include_deleted) override {
    const auto lease = Acquire();
    DuckStatement statement(
        Slot(), include_deleted ? sql::kListIndexesForTableIncludingDeleted : sql::kListIndexes);
    statement.BindInt64(1, table_id);
    Require(statement, include_deleted ? "list indexes including deleted" : "list indexes");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListDroppedIndexes(int64_t table_id) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListDroppedIndexes);
    statement.BindInt64(1, table_id);
    Require(statement, "list dropped indexes");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListIndexes() override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListAllIndexes);
    Require(statement, "list indexes");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListAllIndexesAtSnapshot(int64_t snapshot_tsn) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListAllIndexesAtSnapshot);
    statement.BindInt64(1, snapshot_tsn);
    Require(statement, "list indexes at snapshot");
    return ReadIndexRows(statement);
  }

  std::vector<IndexInfo> ListIndexes(bool include_deleted) override {
    const auto lease = Acquire();
    DuckStatement statement(
        Slot(), include_deleted ? sql::kListAllIndexesIncludingDeleted : sql::kListAllIndexes);
    Require(statement, include_deleted ? "list indexes including deleted" : "list indexes");
    return ReadIndexRows(statement);
  }

  std::vector<FunctionInfo> ListFunctions() override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kListFunctions);
    Require(statement, "list functions");
    return ReadFunctionRows(statement);
  }

private:
  bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionVisibleVersion);
    statement.BindInt64(1, table_id);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "read the visible dataset version");
    if (statement.Rows() == 0) {
      statement.Release();
      return false;
    }
    version = statement.Int64At(0, 0, "the visible dataset version");
    statement.Release();
    return true;
  }
  [[nodiscard]] MetadataBackend Backend() const override {
    return MetadataBackend::Duckdb;
  }

  int64_t NextCommitTsn() {
    (void)ExecuteWrite("ensure timestamp oracle", sql::kTimestampOracleEnsure, {});
    (void)ExecuteWrite("increment timestamp oracle", sql::kTimestampOracleIncrement, {});
    DuckStatement latest(Slot(), sql::kTimestampOracleSelect);
    Require(latest, "read the allocated commit tsn");
    if (latest.Rows() == 0) {
      latest.Release();
      throw MetadataError("metadata: timestamp oracle row is missing");
    }
    const auto value = latest.Int64At(0, 0, "the allocated commit tsn");
    latest.Release();
    (void)ExecuteWrite("record commit timestamp", sql::kTransactionInsertCommit,
                       {ParamNumber(value), ParamNumber(NowUnixSeconds())});
    return value;
  }

  bool LookupCatalogSchema(int64_t catalog_id, const std::string& name, int64_t snapshot_tsn,
                           SchemaInfo& result) override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kObjectVersionLookupSchema);
    rows.BindInt64(1, catalog_id);
    rows.BindText(2, name);
    rows.BindInt64(3, snapshot_tsn);
    Require(rows, "lookup catalog schema");
    const bool found = ReadSingleSchemaVersionRow(rows, result);
    rows.Release();
    return found;
  }

  bool LookupCatalogTable(int64_t schema_id, const std::string& name, int64_t snapshot_tsn,
                          TableInfo& result) override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kObjectVersionLookupTable);
    rows.BindInt64(1, schema_id);
    rows.BindText(2, name);
    rows.BindInt64(3, snapshot_tsn);
    Require(rows, "lookup catalog table");
    const bool found = ReadSingleTableVersionRow(rows, result);
    rows.Release();
    return found;
  }

  void ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                          std::vector<SchemaInfo>& out) override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kObjectVersionListSchemas);
    rows.BindInt64(1, catalog_id);
    rows.BindInt64(2, snapshot_tsn);
    Require(rows, "list catalog schemas");
    for (auto& schema : ReadSchemaVersionRows(rows)) {
      out.push_back(std::move(schema));
    }
    rows.Release();
  }

  void ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                         std::vector<TableInfo>& out) override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kObjectVersionListTables);
    rows.BindInt64(1, schema_id);
    rows.BindInt64(2, snapshot_tsn);
    Require(rows, "list catalog tables");
    for (auto& table : ReadTableVersionRows(rows)) {
      out.push_back(std::move(table));
    }
    rows.Release();
  }

  void PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                         const TransactionParticipant& participant) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      const auto now = NowIso8601();
      (void)ExecuteWrite("ensure transaction", sql::kTransactionEnsureTx,
                         {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
      if (participant.write_mode == "base_write") {
        MetadataWrites<DuckdbMetadataStore>::RequireNoRow(
            *this, sql::kTransactionActiveBaseParticipant,
            {ParamNumber(participant.table_id), ParamText(txid)}, "check active base participant");
      }
      if (!participant.memwal) {
        MetadataWrites<DuckdbMetadataStore>::InsertBaselineVisibility(
            *this, "insert baseline visibility", participant.table_id, participant.base_version,
            participant.path, txid);
      }
      MetadataWrites<DuckdbMetadataStore>::InsertTransactionParticipant(*this, txid, participant);
      (void)ExecuteWrite("touch transaction", sql::kTransactionTouch,
                         {ParamText(now), ParamText(txid)});
    });
  }

  void ListTransactionMemWalArtifacts(
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionSelectParticipantMemWalRanges);
    statement.BindText(1, txid);
    Require(statement, "list transaction memwal artifacts");
    for (auto& artifact : ReadTextPairRows(statement)) {
      out.push_back(std::move(artifact));
    }
    statement.Release();
  }

  void SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                               const std::string& write_mode) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      if (write_mode == "base_write") {
        MetadataWrites<DuckdbMetadataStore>::RequireNoRow(
            *this, sql::kTransactionActiveBaseParticipant, {ParamNumber(table_id), ParamText(txid)},
            "check active base participant");
      }
      (void)ExecuteWrite("set participant conflict mode",
                         sql::kTransactionUpdateParticipantWriteMode,
                         {ParamText(write_mode), ParamText(txid), ParamNumber(table_id)});
      (void)ExecuteWrite("touch transaction", sql::kTransactionTouch,
                         {ParamText(NowIso8601()), ParamText(txid)});
    });
  }

  int64_t AllocateTableId() override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kTransactionAllocateTableId);
    Require(rows, "allocate table id");
    const auto id = rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated table id") : 0;
    rows.Release();
    return id;
  }

  int64_t AllocateSchemaId() override {
    const auto lease = Acquire();
    DuckStatement rows(Slot(), sql::kTransactionAllocateSchemaId);
    Require(rows, "allocate schema id");
    const auto id = rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated schema id") : 0;
    rows.Release();
    return id;
  }

  void VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                 std::vector<std::string>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionSelectMemWalVisible);
    statement.BindInt64(1, table_id);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "list visible memwal transactions");
    for (auto& txid : ReadTextRows(statement)) {
      out.push_back(std::move(txid));
    }
    statement.Release();
  }

  void VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                           std::vector<std::string>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionSelectMemWalRanges);
    statement.BindInt64(1, table_id);
    statement.BindInt64(2, snapshot_tsn);
    Require(statement, "list visible memwal ranges");
    for (auto& range_entry : ReadTextRows(statement)) {
      out.push_back(std::move(range_entry));
    }
    statement.Release();
  }

  void ListVisibleVersionHistory(int64_t table_id, std::vector<VisibleVersionRow>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionListVisibleHistory);
    statement.BindInt64(1, table_id);
    Require(statement, "list visible version history");
    for (auto& entry : ReadVisibleVersionRows(statement)) {
      out.push_back(std::move(entry));
    }
    statement.Release();
  }

  void ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionListLedgerTables);
    Require(statement, "list ledger tables");
    for (auto& entry : ReadLedgerTablePathRows(statement)) {
      out.push_back(std::move(entry));
    }
    statement.Release();
  }

  void ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,
                    std::vector<GcTask>& out) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      const auto now = NowUnixSeconds();
      DuckStatement statement(Slot(), sql::kTransactionSelectClaimableGcTasks);
      statement.BindInt64(1, now);
      statement.BindInt64(2, limit);
      Require(statement, "list claimable gc tasks");
      std::vector<GcTask> claimed = ReadGcTaskRows(statement);
      for (auto& task : claimed) {
        task.claimed_by = owner;
        task.claim_expires_at_unix_seconds = now + ttl_seconds;
      }
      statement.Release();
      for (const auto& task : claimed) {
        (void)ExecuteWrite("claim gc task", sql::kTransactionClaimGcTask,
                           {ParamText(owner), ParamNumber(task.claim_expires_at_unix_seconds),
                            ParamText(NowIso8601()), ParamNumber(task.task_id)});
      }
      out.insert(out.end(), claimed.begin(), claimed.end());
    });
  }

  void ListStaleTransactions(int64_t before_unix_seconds, std::vector<std::string>& out) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionListStaleTransactions);
    statement.BindText(1, Iso8601FromUnixSeconds(before_unix_seconds));
    Require(statement, "list stale transactions");
    for (auto& txid : ReadTextRows(statement)) {
      out.push_back(std::move(txid));
    }
    statement.Release();
  }

  bool SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) override {
    const auto lease = Acquire();
    DuckStatement statement(Slot(), sql::kTransactionRetentionFloor);
    statement.BindInt64(1, unix_seconds);
    Require(statement, "read the snapshot tsn at time");
    snapshot_tsn = statement.Rows() == 0 ? 0 : statement.Int64At(0, 0, "the snapshot tsn at time");
    statement.Release();
    return true;
  }

private:
  class ScopedConnection {
  public:
    ScopedConnection(DuckdbMetadataStore* store, ConnectionSlot* slot)
        : store_(store), slot_(slot) {}
    ScopedConnection(const ScopedConnection&) = delete;
    ScopedConnection& operator=(const ScopedConnection&) = delete;
    ScopedConnection(ScopedConnection&& other) noexcept : store_(other.store_), slot_(other.slot_) {
      other.slot_ = nullptr;
    }
    ScopedConnection& operator=(ScopedConnection&&) = delete;
    ~ScopedConnection() {
      if (slot_ != nullptr) {
        DuckdbMetadataStore::Binding::Clear(store_);
        store_->Release();
      }
    }

    [[nodiscard]] DuckConnection& Get() const {
      return slot_->Get();
    }

  private:
    DuckdbMetadataStore* store_ = nullptr;
    ConnectionSlot* slot_ = nullptr;
  };

  [[nodiscard]] ConnectionSlot& Slot() const {
    ConnectionSlot* const slot = Binding::Slot(this);
    if (slot == nullptr) {
      throw MetadataError("metadata: a metadata statement ran without a borrowed connection");
    }
    return *slot;
  }

  ScopedConnection Acquire() {
    std::unique_lock<std::mutex> lock(pool_mutex_);
    pool_available_.wait(lock, [this] { return !leased_; });
    leased_ = true;
    lock.unlock();
    Binding::Set(this, &slot_);
    return {this, &slot_};
  }

  void Release() {
    std::lock_guard<std::mutex> const guard(pool_mutex_);
    leased_ = false;
    pool_available_.notify_one();
  }

  bool ReadCatalog(const std::string& name, CatalogInfo& catalog) {
    DuckStatement statement(Slot(), sql::kGetCatalog);
    statement.BindText(1, name);
    Require(statement, "read catalog");
    return ReadSingleCatalogRow(statement, catalog);
  }

  bool ReadSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) {
    DuckStatement statement(Slot(), sql::kGetSchema);
    statement.BindInt64(1, catalog_id);
    statement.BindText(2, name);
    Require(statement, "read schema");
    return ReadSingleSchemaRow(statement, schema);
  }

  bool ReadTable(int64_t schema_id, const std::string& name, TableInfo& table) {
    DuckStatement statement(Slot(), sql::kGetTable);
    statement.BindInt64(1, schema_id);
    statement.BindText(2, name);
    Require(statement, "read table");
    return ReadSingleTableRow(statement, table);
  }

  bool ReadTableById(int64_t table_id, TableInfo& table) {
    DuckStatement statement(Slot(), sql::kGetTableById);
    statement.BindInt64(1, table_id);
    Require(statement, "read table by id");
    return ReadSingleTableRow(statement, table);
  }

  bool RenameRow(int64_t table_id, const std::string& name, int64_t expected_version) {
    DuckStatement statement(Slot(), sql::kRenameTable);
    statement.BindText(1, name);
    statement.BindText(2, NowIso8601());
    statement.BindInt64(3, table_id);
    statement.BindInt64(4, expected_version);
    Require(statement, "rename table");
    return statement.ChangedRow("rename table");
  }

  bool ColumnPresent(const char* table, const char* column) {
    DuckStatement statement(Slot(), sql::kProbeColumn);
    statement.BindText(1, table);
    statement.BindText(2, column);
    Require(statement, "inspect a metadata column");
    const bool present = statement.Rows() > 0;
    statement.Release();
    return present;
  }

  bool ReadIndex(const std::string& name, IndexInfo& index) {
    DuckStatement statement(Slot(), sql::kGetIndex);
    statement.BindText(1, name);
    Require(statement, "read index");
    return ReadSingleIndexRow(statement, index);
  }

  bool ReadFunction(const std::string& name, FunctionInfo& result) {
    DuckStatement statement(Slot(), sql::kGetFunction);
    statement.BindText(1, name);
    Require(statement, "read function");
    return ReadSingleFunctionRow(statement, result);
  }

  static void Require(DuckStatement& statement, std::string_view operation) {
    if (statement.Run()) {
      return;
    }
    throw MetadataError("metadata: cannot " + std::string(operation) + ": " + statement.Error());
  }

  template <class Backend>
  friend TableUpdateResult hyleon::metadata::SwapTablesOf(Backend& backend, int64_t first_id,
                                                          int64_t second_id, int64_t first_version,
                                                          int64_t second_version);

  template <class Backend, class Body>
  friend void hyleon::metadata::RunMetadataTransaction(Backend& backend, Body&& body);

  template <class Backend>
  friend struct hyleon::metadata::MetadataWrites;

  template <class Backend>
  friend struct hyleon::metadata::TransactionLifecycle;

  friend struct hyleon::metadata::MetadataStoreDelegates<DuckdbMetadataStore>;

  DuckStatement Read(const char* statement, const MetadataParams& params,
                     std::string_view operation) {
    DuckStatement prepared(Slot(), statement);
    BindParams(prepared, params);
    Require(prepared, operation);
    return prepared;
  }

  MetadataWriteOutcome ExecuteWrite(std::string_view operation, const char* statement,
                                    const MetadataParams& params) {
    DuckStatement prepared(Slot(), statement);
    BindParams(prepared, params);
    if (!prepared.Run()) {
      const bool duplicate = prepared.IsDuplicate();
      const std::string error = prepared.Error();
      if (duplicate) {
        return MetadataWriteOutcome::Duplicate;
      }
      throw MetadataError("metadata: cannot " + std::string(operation) + ": " + error);
    }
    const bool changed = prepared.ChangedRow(std::string(operation));
    prepared.Release();
    return changed ? MetadataWriteOutcome::Changed : MetadataWriteOutcome::Unchanged;
  }

  bool ReadExists(const char* probe, const MetadataParams& params,
                  std::string_view operation = "check whether a row is present") {
    DuckStatement statement(Slot(), probe);
    BindParams(statement, params);
    Require(statement, operation);
    const bool present = statement.Rows() > 0;
    statement.Release();
    return present;
  }

  static void BindParams(DuckStatement& statement, const MetadataParams& params) {
    for (std::size_t index = 0; index < params.size(); index++) {
      const auto& parameter = params[index];
      const auto position = static_cast<int64_t>(index + 1);
      switch (parameter.kind) {
        case MetadataParamKind::Text:
          statement.BindText(position, parameter.text);
          break;
        case MetadataParamKind::Integer:
          statement.BindInt64(position, parameter.integer);
          break;
        case MetadataParamKind::Boolean:
          statement.BindBoolean(position, parameter.boolean);
          break;
      }
    }
  }

  static const char* TransactionBeginStatement() {
    return "BEGIN TRANSACTION";
  }

  [[nodiscard]] bool TransactionOpen() const {
    const ConnectionSlot* const slot = Binding::Slot(this);
    return slot != nullptr && slot->Get().Raw().context != nullptr &&
           slot->Get().Raw().context->HasActiveTransaction();
  }

  duckdb::Connection& Conn() {
    if (!broken_reason_.empty()) {
      throw MetadataError(broken_reason_);
    }
    return Slot().Get().Raw();
  }

  bool RebuildConnection(std::string& failure) {
    try {
      auto rebuilt = std::make_unique<duckdb::Connection>(*database_);
      if (rebuilt->context != nullptr && rebuilt->context->HasActiveTransaction()) {
        failure = "a rebuilt duckdb connection still reports an open transaction";
        broken_reason_ =
            "metadata: the duckdb metadata connection cannot be restored after a failed "
            "transaction: " +
            failure;
        return false;
      }
      Slot().Get().Replace(std::move(rebuilt));
      broken_reason_.clear();
      return true;
    } catch (const std::exception& error) {
      pgwire::RethrowIfFatal(error, pgwire::FailureGranularity::Row);
      failure = pgwire::DescribeFailure(error, "the engine gave no reason").message;
    } catch (...) {
      failure = pgwire::DescribeCaughtException("the engine gave no reason").message;
    }
    broken_reason_ =
        "metadata: the duckdb metadata connection cannot be restored after a failed transaction: " +
        failure;
    return false;
  }

  pgwire::FailureReport CleanupTransaction() {
    return CleanupTransactionFailure([this] { return RollbackTransaction(); },
                                     kDuckdbTransactionName, "the engine gave no reason",
                                     broken_reason_);
  }

  pgwire::FailureReport RollbackTransaction() {
    if (!TransactionOpen()) {
      return {};
    }
    pgwire::FailureReport failure;
    auto result = Slot().Get().Raw().Query(std::string(kRollbackStatement));
    if (result == nullptr) {
      failure = TransactionFailure(kRollbackStatement, "",
                                   "the duckdb backend returned no result for ROLLBACK");
    } else if (result->HasError()) {
      const duckdb::ErrorData& error = result->GetErrorObject();
      failure = TransactionFailure(kRollbackStatement, error.Type(), error.Message());
    }
    if (!TransactionOpen()) {
      return failure;
    }
    std::string rebuild_failure;
    if (!RebuildConnection(rebuild_failure)) {
      pgwire::FailureReport rebuild;
      rebuild.message = rebuild_failure;
      return MergeTransactionFailure(failure, kDuckdbTransactionName, rebuild, failure.sqlstate);
    }
    if (failure.message.empty()) {
      failure = TransactionFailure(
          kRollbackStatement, "",
          "the duckdb transaction stayed open after ROLLBACK, so the connection was rebuilt");
    }
    return failure;
  }

  bool TryExecute(const std::string& statement_text, std::string& failure) {
    auto result = Conn().Query(statement_text);
    const bool rollback = statement_text == kRollbackStatement;
    if (result == nullptr) {
      failure = rollback ? TransactionStatementFailure(
                               kRollbackStatement,
                               "the duckdb backend returned no result for " + statement_text)
                         : "the duckdb backend returned no result for " + statement_text;
      return false;
    }
    if (result->HasError()) {
      failure = rollback ? TransactionStatementFailure(kRollbackStatement,
                                                       result->GetErrorObject().Type(),
                                                       result->GetErrorObject().Message())
                         : result->GetErrorObject().Message();
      return false;
    }
    return true;
  }

  bool TryExecuteCommit(std::string& failure) {
    const std::string_view statement(kCommitStatement);
    auto result = Conn().Query(std::string(statement));
    if (result != nullptr && !result->HasError()) {
      return true;
    }
    const pgwire::FailureReport reported =
        result == nullptr
            ? pgwire::DescribeFailure("the duckdb backend returned no result for " +
                                      std::string(statement))
            : pgwire::DescribeFailure(result->GetErrorObject(), std::string(statement));
    failure = TransactionFailure(statement, reported.sqlstate, reported.message).message;
    return false;
  }

  void Execute(const std::string& statement_text) {
    std::string failure;
    if (TryExecute(statement_text, failure)) {
      return;
    }
    throw MetadataError("metadata: statement failed: " + failure);
  }

  int64_t CountRows(const char* statement_text) {
    DuckStatement statement(Slot(), statement_text);
    Require(statement, "inspect the metadata registry");
    const int64_t count = statement.Rows() == 0 ? 0 : statement.Int64At(0, 0, "a row count");
    statement.Release();
    return count;
  }

  struct Bound {
    const DuckdbMetadataStore* store = nullptr;
    ConnectionSlot* slot = nullptr;
  };

  struct Binding {
    static Bound& ThreadBound() {
      thread_local Bound holder;
      return holder;
    }

    static void Set(DuckdbMetadataStore* store, ConnectionSlot* slot) {
      Bound& holder = ThreadBound();
      holder.store = store;
      holder.slot = slot;
    }

    static ConnectionSlot* Slot(const DuckdbMetadataStore* store) {
      const Bound& holder = ThreadBound();
      return holder.store == store ? holder.slot : nullptr;
    }

    static void Clear(DuckdbMetadataStore* store) {
      Bound& holder = ThreadBound();
      if (holder.store == store) {
        holder.store = nullptr;
        holder.slot = nullptr;
      }
    }
  };

  std::mutex pool_mutex_;
  std::condition_variable pool_available_;
  ConnectionSlot slot_;
  bool leased_ = false;
  bool session_transaction_ = false;
  duckdb::shared_ptr<duckdb::DuckDB> database_;
  std::string broken_reason_;
};

}

std::unique_ptr<MetadataStore> CreateDuckdbMetadataStore(const MetadataConfig& config) {
  return std::make_unique<DuckdbMetadataStore>(config);
}

}
