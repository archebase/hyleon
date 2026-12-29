#include "metadata/metadata_store.hpp"
#include "metadata_internal.hpp"
#include "metadata_sql.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/errors.hpp"

#include <libpq-fe.h>
#include <postgres_ext.h>

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::metadata {

namespace {

using ParamList = std::vector<std::optional<std::string>>;

constexpr const char* kUniqueViolationSqlState = "23505";

std::string PostgresIntegerArray(const std::vector<int64_t>& values) {
  std::string text = "{";
  for (std::size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      text.push_back(',');
    }
    text += std::to_string(values[index]);
  }
  text.push_back('}');
  return text;
}

std::optional<std::string> Text(const std::string& value) {
  return {value};
}

std::optional<std::string> Number(int64_t value) {
  return {std::to_string(value)};
}

std::optional<std::string> Boolean(bool value) {
  return {std::string(hyleon::pgwire::BoolText(value))};
}

class PgResult {
public:
  PgResult(PGresult* result) : result_(result) {}
  PgResult(const PgResult&) = delete;
  PgResult& operator=(const PgResult&) = delete;
  PgResult(PgResult&& other) noexcept : result_(other.result_) {
    other.result_ = nullptr;
  }
  PgResult& operator=(PgResult&&) = delete;

  ~PgResult() {
    if (result_ != nullptr) {
      PQclear(result_);
    }
  }

  [[nodiscard]] int Rows() const {
    if (result_ == nullptr) {
      return 0;
    }
    return PQntuples(result_);
  }

  [[nodiscard]] std::string TextAt(int64_t row, int column) const {
    if (result_ == nullptr) {
      return {};
    }
    const auto row_index = static_cast<int>(row);
    if (PQgetisnull(result_, row_index, column) != 0) {
      return {};
    }
    return {PQgetvalue(result_, row_index, column)};
  }

  [[nodiscard]] int64_t Int64At(int64_t row, int column,
                                std::string_view where = "a read result") const {
    const auto value = TextAt(row, column);
    return value.empty() ? 0 : ParseMetadataInteger(value, where);
  }

  [[nodiscard]] bool BooleanAt(int64_t row, int column,
                               std::string_view where = "a read result") const {
    const auto value = TextAt(row, column);
    if (value == "t" || value == "true") {
      return true;
    }
    if (value == "f" || value == "false") {
      return false;
    }
    if (value.empty()) {
      return false;
    }
    throw MetadataError("metadata: " + std::string(where) + " holds '" + value +
                        "', which is not a boolean");
  }

  [[nodiscard]] bool ChangedRow(std::string_view statement = "the statement") const {
    if (result_ == nullptr) {
      return false;
    }
    const char* const tuples = PQcmdTuples(result_);
    if (tuples == nullptr || *tuples == '\0') {
      return false;
    }
    return ParseMetadataInteger(tuples, "the changed row count of " + std::string(statement)) > 0;
  }

  [[nodiscard]] bool IsDuplicate() const {
    if (result_ == nullptr) {
      return false;
    }
    const char* const state = PQresultErrorField(result_, PG_DIAG_SQLSTATE);
    if (state != nullptr && std::string(state) == kUniqueViolationSqlState) {
      return true;
    }
    const char* const message = PQresultErrorMessage(result_);
    return message != nullptr && IsUniqueConstraintViolation(message);
  }

  [[nodiscard]] std::string Error() const {
    if (result_ == nullptr) {
      return "the statement returned no result handle";
    }
    const char* const message = PQresultErrorMessage(result_);
    return message == nullptr ? "unknown error" : PgErrorText(message);
  }

private:
  PGresult* result_ = nullptr;
};

class PostgresMetadataStore final : public MetadataStoreDelegates<PostgresMetadataStore> {
public:
  explicit PostgresMetadataStore(const MetadataConfig& config) : dsn_(config.dsn) {
    if (config.dsn.empty()) {
      throw MetadataError("metadata: the postgres backend needs a connection string");
    }
    const int64_t pool_size = std::clamp<int64_t>(config.pool_size, 1, 255);
    for (int64_t index = 0; index < pool_size; index++) {
      connections_.push_back(std::make_unique<ConnectionSlot>());
    }
    connections_.front()->handle = ConnectFirst(config.dsn);
  }

  ~PostgresMetadataStore() override {
    for (auto& slot : connections_) {
      if (slot->handle != nullptr) {
        PQfinish(slot->handle);
        slot->handle = nullptr;
      }
    }
  }
  PostgresMetadataStore(const PostgresMetadataStore&) = delete;
  PostgresMetadataStore& operator=(const PostgresMetadataStore&) = delete;
  PostgresMetadataStore(PostgresMetadataStore&&) = delete;
  PostgresMetadataStore& operator=(PostgresMetadataStore&&) = delete;

  void BeginSessionTransaction() override {
    if (session_transaction_) {
      throw MetadataError("metadata: a session transaction is already active");
    }
    const auto lease = Acquire();
    Execute(TransactionBeginStatement());
    session_transaction_ = true;
  }

  void CommitSessionTransaction() override {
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
          kPostgresTransactionName, cleanup, cleanup.sqlstate);
      throw MetadataError(merged.message, merged.sqlstate);
    }
    session_transaction_ = false;
  }

  void RollbackSessionTransaction() override {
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
          [this](const std::string& statement) { return CountRow(statement); },
          [this] {
            auto version = Query(sql::kSelectMetadataVersion, {});
            return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                       : version.Int64At(0, 0, "the metadata schema version");
          });
    };
    MetadataRegistryState registry = read_registry();
    ReadLegacyMetadataRegistryState(
        registry, [this](const std::string& statement) { return CountRow(statement); },
        [this] {
          auto version = Query(sql::kSelectLegacyMetadataVersion, {});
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
        return CountRow(statement) > 0;
      };
      auto sequence_exists = [this](const char* sequence) {
        const std::string statement =
            "SELECT count(*) FROM information_schema.sequences WHERE sequence_name = '" +
            std::string(sequence) +
            "' AND sequence_catalog = current_database() AND sequence_schema = current_schema()";
        return CountRow(statement) > 0;
      };
      RunMetadataTransaction(*this, [&] {
        RenameLegacyMetadataTablesAndSequences(
            [this](const std::string& statement) { Execute(statement); }, table_exists,
            sequence_exists,
            [this](const char* old_name, const char* new_name) {
              Execute("ALTER SEQUENCE " + std::string(old_name) + " RENAME TO " +
                      std::string(new_name));
            });
        Execute(R"SQL(DO $$
DECLARE
  row record;
BEGIN
  FOR row IN
    SELECT constraint_name.conname AS old_name,
           constraint_name.conrelid::regclass::text AS table_name,
           'hyleon_' || substr(constraint_name.conname, 7) AS new_name
    FROM pg_constraint constraint_name
    JOIN pg_class table_name ON table_name.oid = constraint_name.conrelid
    JOIN pg_namespace table_schema ON table_schema.oid = table_name.relnamespace
    WHERE table_schema.nspname = current_schema()
      AND substr(constraint_name.conname, 1, 6) = 'alloy_'
  LOOP
    EXECUTE format('ALTER TABLE %s RENAME CONSTRAINT %I TO %I', row.table_name, row.old_name,
                   row.new_name);
  END LOOP;
  FOR row IN
    SELECT index_name.relname AS old_name,
           'hyleon_' || substr(index_name.relname, 7) AS new_name
    FROM pg_class index_name
    JOIN pg_namespace index_schema ON index_schema.oid = index_name.relnamespace
    WHERE index_name.relkind = 'i'
      AND index_schema.nspname = current_schema()
      AND substr(index_name.relname, 1, 6) = 'alloy_'
  LOOP
    EXECUTE format('ALTER INDEX %I RENAME TO %I', row.old_name, row.new_name);
  END LOOP;
END
$$)SQL");
      });
      registry = read_registry();
    }
    const int64_t previous_version = registry.recorded_version;
    Execute(MetadataSchemaDdl(MetadataBackend::Postgres));
    if (registry.recorded_version != kNoMetadataSchemaVersion &&
        registry.recorded_version < kMetadataSchemaVersion) {
      RunMetadataColumnMigrations(
          [this](const char* table, const char* column) { return ColumnPresent(table, column); },
          [this](const std::string& statement) { Execute(statement); });
    }
    if (registry.recorded_version == kNoMetadataSchemaVersion) {
      (void)Query(sql::kInsertMetadataVersion,
                  {Number(kMetadataSchemaVersion), Text(NowIso8601())});
    } else if (registry.recorded_version < kMetadataSchemaVersion) {
      (void)Query(sql::kUpdateMetadataVersion,
                  {Number(kMetadataSchemaVersion), Text(NowIso8601())});
    }
    (void)Query(sql::kSeedIndexVersions, {});
    return previous_version;
  }

  std::vector<CatalogInfo> ListCatalogs() override {
    const auto lease = Acquire();
    auto result = Query(sql::kListCatalogs, {});
    return ReadCatalogRows(result);
  }

  std::vector<CatalogInfo> ListAllCatalogs() override {
    const auto lease = Acquire();
    auto result = Query(sql::kListAllCatalogs, {});
    return ReadCatalogRows(result);
  }

  CatalogTree ListCatalogTrees(bool include_dropped_catalogs,
                               bool include_dropped_tables) override {
    const auto lease = Acquire();
    CatalogTree tree;
    {
      auto result =
          Query(include_dropped_catalogs ? sql::kListAllCatalogs : sql::kListCatalogs, {});
      tree.catalogs = ReadCatalogRows(result);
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
      auto result = Query(sql::kListLiveSchemasOfCatalogs, {CatalogIdArray(catalog_ids)});
      tree.schemas = ReadSchemaRows(result);
    }
    {
      auto result = Query(include_dropped_tables ? sql::kListDroppedTablesOfCatalogs
                                                 : sql::kListLiveTablesOfCatalogs,
                          {CatalogIdArray(catalog_ids)});
      tree.tables = ReadTableRows(result);
    }
    return tree;
  }

  bool GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetCatalogById, {Number(catalog_id)});
    return ReadSingleCatalogRow(result, catalog);
  }

  bool GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetDeletedCatalog, {Text(name)});
    return ReadSingleCatalogRow(result, catalog);
  }

  bool GetSchemaById(int64_t schema_id, SchemaInfo& schema) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetSchemaById, {Number(schema_id)});
    return ReadSingleSchemaRow(result, schema);
  }

  std::vector<SchemaInfo> ListSchemas(int64_t catalog_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListSchemas, {Number(catalog_id)});
    return ReadSchemaRows(result);
  }

  std::vector<SchemaInfo> ListDroppedSchemas(int64_t catalog_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListDroppedSchemas, {Number(catalog_id)});
    return ReadSchemaRows(result);
  }

  bool GetDeletedSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetDeletedSchema, {Number(catalog_id), Text(name)});
    return ReadSingleSchemaRow(result, schema);
  }

  bool GetDeletedTable(int64_t schema_id, const std::string& name, TableInfo& table) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetDeletedTable, {Number(schema_id), Text(name)});
    return ReadSingleTableRow(result, table);
  }

  bool GetTableById(int64_t table_id, TableInfo& table) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetTableById, {Number(table_id)});
    return ReadSingleTableRow(result, table);
  }

  std::vector<TableInfo> ListTables(int64_t schema_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListTables, {Number(schema_id)});
    return ReadTableRows(result);
  }

  std::vector<TableInfo> ListDroppedTables(int64_t schema_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListDroppedTables, {Number(schema_id)});
    return ReadTableRows(result);
  }

  bool GetPartitionSpec(int64_t table_id, PartitionSpecInfo& spec) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kGetPartitionSpec, {Number(table_id)});
    return ReadSinglePartitionSpecRow(rows, spec);
  }

  std::vector<PartitionInfo> ListPartitions(int64_t table_id) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kListPartitions, {Number(table_id)});
    return ReadPartitionRows(rows);
  }

  bool GetPartition(int64_t table_id, const std::string& name, PartitionInfo& partition) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kGetPartition, {Number(table_id), Text(name)});
    return ReadSinglePartitionRow(rows, partition);
  }

  std::vector<StatisticsInfo> ListStatistics(int64_t table_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListStatistics, {Number(table_id)});
    return ReadStatisticsRows(result);
  }

  bool GetIndexById(int64_t index_id, IndexInfo& index) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetIndexById, {Number(index_id)});
    return ReadSingleIndexRow(result, index);
  }

  bool GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn,
                          IndexInfo& index) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetIndexAtSnapshot, {Text(name), Number(snapshot_tsn)});
    return ReadSingleIndexRow(result, index);
  }

  bool GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn, IndexInfo& index) override {
    const auto lease = Acquire();
    auto result = Query(sql::kGetIndexByIdAtSnapshot, {Number(index_id), Number(snapshot_tsn)});
    return ReadSingleIndexRow(result, index);
  }

  std::vector<IndexInfo> ListIndexes(int64_t table_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListIndexes, {Number(table_id)});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListIndexesAtSnapshot(int64_t table_id, int64_t snapshot_tsn) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListIndexesAtSnapshot, {Number(table_id), Number(snapshot_tsn)});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListIndexesForTable(int64_t table_id, bool include_deleted) override {
    const auto lease = Acquire();
    auto result =
        Query(include_deleted ? sql::kListIndexesForTableIncludingDeleted : sql::kListIndexes,
              {Number(table_id)});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListDroppedIndexes(int64_t table_id) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListDroppedIndexes, {Number(table_id)});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListIndexes() override {
    const auto lease = Acquire();
    auto result = Query(sql::kListAllIndexes, {});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListAllIndexesAtSnapshot(int64_t snapshot_tsn) override {
    const auto lease = Acquire();
    auto result = Query(sql::kListAllIndexesAtSnapshot, {Number(snapshot_tsn)});
    return ReadIndexRows(result);
  }

  std::vector<IndexInfo> ListIndexes(bool include_deleted) override {
    const auto lease = Acquire();
    auto result =
        Query(include_deleted ? sql::kListAllIndexesIncludingDeleted : sql::kListAllIndexes, {});
    return ReadIndexRows(result);
  }

  std::vector<FunctionInfo> ListFunctions() override {
    const auto lease = Acquire();
    auto result = Query(sql::kListFunctions, {});
    return ReadFunctionRows(result);
  }

private:
  bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) override {
    const auto lease = Acquire();
    auto result = Query(sql::kTransactionVisibleVersion, {Number(table_id), Number(snapshot_tsn)});
    if (result.Rows() == 0) {
      return false;
    }
    version = result.Int64At(0, 0, "the visible dataset version");
    return true;
  }
  MetadataBackend Backend() const override {
    return MetadataBackend::Postgres;
  }

  int64_t NextCommitTsn() {
    (void)ExecuteWrite("ensure timestamp oracle", sql::kTimestampOracleEnsure, {});
    (void)ExecuteWrite("increment timestamp oracle", sql::kTimestampOracleIncrement, {});
    auto latest = Query(sql::kTimestampOracleSelect, {});
    if (latest.Rows() == 0) {
      throw MetadataError("metadata: timestamp oracle row is missing");
    }
    const auto tsn = latest.Int64At(0, 0, "the allocated commit tsn");
    (void)ExecuteWrite("record commit timestamp", sql::kTransactionInsertCommit,
                       MetadataParams{ParamNumber(tsn), ParamNumber(NowUnixSeconds())});
    return tsn;
  }

  bool LookupCatalogSchema(int64_t catalog_id, const std::string& name, int64_t snapshot_tsn,
                           SchemaInfo& result) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kObjectVersionLookupSchema,
                      {Number(catalog_id), Text(name), Number(snapshot_tsn)});
    return ReadSingleSchemaVersionRow(rows, result);
  }

  bool LookupCatalogTable(int64_t schema_id, const std::string& name, int64_t snapshot_tsn,
                          TableInfo& result) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kObjectVersionLookupTable,
                      {Number(schema_id), Text(name), Number(snapshot_tsn)});
    return ReadSingleTableVersionRow(rows, result);
  }

  void ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                          std::vector<SchemaInfo>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kObjectVersionListSchemas, {Number(catalog_id), Number(snapshot_tsn)});
    for (auto& schema : ReadSchemaVersionRows(rows)) {
      out.push_back(std::move(schema));
    }
  }

  void ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                         std::vector<TableInfo>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kObjectVersionListTables, {Number(schema_id), Number(snapshot_tsn)});
    for (auto& table : ReadTableVersionRows(rows)) {
      out.push_back(std::move(table));
    }
  }

  void PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                         const TransactionParticipant& participant) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      const auto now = NowIso8601();
      (void)ExecuteWrite(
          "ensure transaction", sql::kTransactionEnsureTx,
          MetadataParams{ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
      if (participant.write_mode == "base_write") {
        (void)Query(sql::kTransactionLockTableForBase, {Number(participant.table_id)});
        MetadataWrites<PostgresMetadataStore>::RequireNoRow(
            *this, sql::kTransactionActiveBaseParticipant,
            {ParamNumber(participant.table_id), ParamText(txid)}, "check active base participant");
      }
      if (!participant.memwal) {
        MetadataWrites<PostgresMetadataStore>::InsertBaselineVisibility(
            *this, "insert baseline visibility", participant.table_id, participant.base_version,
            participant.path, txid);
      }
      MetadataWrites<PostgresMetadataStore>::InsertTransactionParticipant(*this, txid, participant);
      (void)ExecuteWrite("touch transaction", sql::kTransactionTouch,
                         MetadataParams{ParamText(now), ParamText(txid)});
    });
  }

  void SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                               const std::string& write_mode) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      const auto now = NowIso8601();
      if (write_mode == "base_write") {
        (void)Query(sql::kTransactionLockTableForBase, {Number(table_id)});
        MetadataWrites<PostgresMetadataStore>::RequireNoRow(
            *this, sql::kTransactionActiveBaseParticipant, {ParamNumber(table_id), ParamText(txid)},
            "check active base participant");
      }
      (void)ExecuteWrite(
          "set participant conflict mode", sql::kTransactionUpdateParticipantWriteMode,
          MetadataParams{ParamText(write_mode), ParamText(txid), ParamNumber(table_id)});
      (void)ExecuteWrite("touch transaction", sql::kTransactionTouch,
                         MetadataParams{ParamText(now), ParamText(txid)});
    });
  }

  void ListTransactionMemWalArtifacts(
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionSelectParticipantMemWalRanges, {Text(txid)});
    for (auto& artifact : ReadTextPairRows(rows)) {
      out.push_back(std::move(artifact));
    }
  }

  int64_t AllocateTableId() override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionAllocateTableId, {});
    return rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated table id") : 0;
  }

  int64_t AllocateSchemaId() override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionAllocateSchemaId, {});
    return rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated schema id") : 0;
  }

  void VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                 std::vector<std::string>& out) override {
    const auto lease = Acquire();
    auto rows =
        Query(sql::kTransactionSelectMemWalVisible, {Number(table_id), Number(snapshot_tsn)});
    for (auto& txid : ReadTextRows(rows)) {
      out.push_back(std::move(txid));
    }
  }

  void VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                           std::vector<std::string>& out) override {
    const auto lease = Acquire();
    auto rows =
        Query(sql::kTransactionSelectMemWalRanges, {Number(table_id), Number(snapshot_tsn)});
    for (auto& range_entry : ReadTextRows(rows)) {
      out.push_back(std::move(range_entry));
    }
  }

  void ListVisibleVersionHistory(int64_t table_id, std::vector<VisibleVersionRow>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionListVisibleHistory, {Number(table_id)});
    for (auto& entry : ReadVisibleVersionRows(rows)) {
      out.push_back(std::move(entry));
    }
  }

  void ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionListLedgerTables, {});
    for (auto& entry : ReadLedgerTablePathRows(rows)) {
      out.push_back(std::move(entry));
    }
  }

  void ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,
                    std::vector<GcTask>& out) override {
    const auto lease = Acquire();
    RunMetadataTransaction(*this, [&]() {
      const auto now = NowUnixSeconds();
      auto rows =
          Query(sql::kTransactionSelectClaimableGcTasksForUpdate, {Number(now), Number(limit)});
      std::vector<GcTask> claimed = ReadGcTaskRows(rows);
      for (auto& task : claimed) {
        task.claimed_by = owner;
        task.claim_expires_at_unix_seconds = now + ttl_seconds;
      }
      for (const auto& task : claimed) {
        (void)ExecuteWrite(
            "claim gc task", sql::kTransactionClaimGcTask,
            MetadataParams{ParamText(owner), ParamNumber(task.claim_expires_at_unix_seconds),
                           ParamText(NowIso8601()), ParamNumber(task.task_id)});
      }
      out.insert(out.end(), claimed.begin(), claimed.end());
    });
  }

  void ListStaleTransactions(int64_t before_unix_seconds, std::vector<std::string>& out) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionListStaleTransactions,
                      {Text(Iso8601FromUnixSeconds(before_unix_seconds))});
    for (auto& txid : ReadTextRows(rows)) {
      out.push_back(std::move(txid));
    }
  }

  bool SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) override {
    const auto lease = Acquire();
    auto rows = Query(sql::kTransactionRetentionFloor, {Number(unix_seconds)});
    snapshot_tsn = rows.Rows() == 0 ? 0 : rows.Int64At(0, 0, "the snapshot tsn at time");
    return true;
  }

private:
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

  friend struct hyleon::metadata::MetadataStoreDelegates<PostgresMetadataStore>;

  PgResult Read(const char* statement, const MetadataParams& params, std::string_view operation) {
    const auto parameters = Params(params);
    return Run(statement, &parameters, false, operation);
  }

  MetadataWriteOutcome ExecuteWrite(std::string_view operation, const char* statement,
                                    const MetadataParams& params) {
    const auto parameters = Params(params);
    auto result = Run(statement, &parameters, true, operation);
    if (result.IsDuplicate()) {
      return MetadataWriteOutcome::Duplicate;
    }
    return result.ChangedRow(std::string(operation)) ? MetadataWriteOutcome::Changed
                                                     : MetadataWriteOutcome::Unchanged;
  }

  bool ReadExists(const char* probe, const MetadataParams& params,
                  std::string_view operation = "check whether a row is present") {
    const auto parameters = Params(params);
    auto result = Run(probe, &parameters, false, operation);
    return result.Rows() > 0;
  }

  static std::optional<std::string> CatalogIdArray(const std::vector<int64_t>& catalog_ids) {
    return {PostgresIntegerArray(catalog_ids)};
  }

  static ParamList Params(const MetadataParams& params) {
    ParamList parameters;
    parameters.reserve(params.size());
    for (const auto& parameter : params) {
      switch (parameter.kind) {
        case MetadataParamKind::Text:
          parameters.push_back(Text(parameter.text));
          break;
        case MetadataParamKind::Integer:
          parameters.push_back(Number(parameter.integer));
          break;
        case MetadataParamKind::Boolean:
          parameters.push_back(Boolean(parameter.boolean));
          break;
      }
    }
    return parameters;
  }

  static const char* TransactionBeginStatement() {
    return "BEGIN ISOLATION LEVEL READ COMMITTED";
  }

  static std::string StatementFailurePrefix(std::string_view operation) {
    return operation.empty() ? std::string("metadata: statement failed: ")
                             : "metadata: cannot " + std::string(operation) + ": ";
  }

  [[nodiscard]] PGconn* Conn() {
    const auto broken = BrokenReason();
    if (!broken.empty()) {
      throw MetadataError(broken);
    }
    auto& active = Active();
    if (active.store != this || active.slot == nullptr || active.slot->handle == nullptr) {
      throw MetadataError("metadata: the postgres metadata connection was not acquired");
    }
    return active.slot->handle;
  }

  [[nodiscard]] MetadataTransactionState TransactionState() {
    switch (PQtransactionStatus(Conn())) {
      case PQTRANS_IDLE:
        return MetadataTransactionState::Idle;
      case PQTRANS_ACTIVE:
      case PQTRANS_INTRANS:
        return MetadataTransactionState::Active;
      case PQTRANS_INERROR:
        return MetadataTransactionState::Failed;
      case PQTRANS_UNKNOWN:
        return MetadataTransactionState::Unknown;
    }
    return MetadataTransactionState::Unknown;
  }

  [[nodiscard]] std::string PgErrorMessage() {
    const std::string text = PgErrorText(PQerrorMessage(Conn()));
    return text.empty() ? "the connection reports no error detail" : text;
  }

  [[nodiscard]] static std::string PgSqlState(PGresult* result) {
    const char* const code = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    return code == nullptr ? std::string() : std::string(code);
  }

  [[nodiscard]] static pgwire::FailureReport PgFailure(std::string_view sqlstate,
                                                       const std::string& detail) {
    return TransactionFailure(kRollbackStatement, sqlstate, detail);
  }

  pgwire::FailureReport CleanupTransaction() {
    std::string broken = BrokenReason();
    auto report =
        CleanupTransactionFailure([this] { return RollbackTransaction(); },
                                  kPostgresTransactionName, "the driver gave no reason", broken);
    if (!broken.empty()) {
      SetBrokenReason(broken);
    }
    return report;
  }

  pgwire::FailureReport RollbackTransaction() {
    const auto state = TransactionState();
    if (state == MetadataTransactionState::Idle) {
      return {};
    }
    pgwire::FailureReport failure;
    const std::string rollback(kRollbackStatement);
    PGresult* const result = PQexec(Conn(), rollback.c_str());
    if (result == nullptr) {
      failure = PgFailure("", PgErrorMessage());
    } else {
      if (PQresultStatus(result) != PGRES_COMMAND_OK) {
        const std::string detail = PgErrorText(PQresultErrorMessage(result));
        failure =
            PgFailure(PgSqlState(result),
                      detail.empty() ? "ROLLBACK returned an unexpected result status" : detail);
      }
      PQclear(result);
    }
    if (!MetadataTransactionNeedsRecovery(TransactionState())) {
      return failure;
    }
    PQreset(Conn());
    const bool restored = Conn() != nullptr && PQstatus(Conn()) == CONNECTION_OK &&
                          !MetadataTransactionNeedsRecovery(TransactionState());
    if (!restored) {
      pgwire::FailureReport rebuild;
      rebuild.message =
          "metadata: the postgres metadata connection cannot be restored after a "
          "failed transaction: " +
          PgErrorMessage();
      rebuild.sqlstate = std::string(TransactionFailureSqlstate(""));
      SetBrokenReason(rebuild.message);
      return MergeTransactionFailure(failure, kPostgresTransactionName, rebuild, failure.sqlstate);
    }
    if (failure.message.empty()) {
      failure.message =
          "the postgres transaction stayed open after ROLLBACK, so the connection was reset";
      failure.sqlstate = std::string(TransactionFailureSqlstate(""));
    }
    return failure;
  }

  bool TryExecute(const std::string& sql, std::string& failure) {
    const auto broken = BrokenReason();
    if (!broken.empty()) {
      throw MetadataError(broken);
    }
    PGresult* const result = PQexec(Conn(), sql.c_str());
    if (result == nullptr) {
      failure =
          sql == kRollbackStatement ? PgFailure("", PgErrorMessage()).message : PgErrorMessage();
      return false;
    }
    const PgResult wrapped(result);
    const auto status = PQresultStatus(result);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
      failure = wrapped.Error();
      return false;
    }
    return true;
  }

  bool TryExecuteCommit(std::string& failure) {
    const auto broken = BrokenReason();
    if (!broken.empty()) {
      throw MetadataError(broken);
    }
    const std::string_view statement(kCommitStatement);
    PGresult* const result = PQexec(Conn(), statement.data());
    if (result == nullptr) {
      failure = TransactionStatementFailure(statement, "the postgres backend returned no result");
      return false;
    }
    const PgResult wrapped(result);
    if (PQresultStatus(result) != PGRES_COMMAND_OK) {
      const std::string code = PgSqlState(result);
      const std::string detail = wrapped.Error();
      failure = TransactionFailure(statement, code, detail).message;
      return false;
    }
    return true;
  }

  bool ReadCatalog(const std::string& name, CatalogInfo& catalog) {
    auto result = Query(sql::kGetCatalog, {Text(name)});
    return ReadSingleCatalogRow(result, catalog);
  }

  bool ReadSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) {
    auto result = Query(sql::kGetSchema, {Number(catalog_id), Text(name)});
    return ReadSingleSchemaRow(result, schema);
  }

  bool ReadTable(int64_t schema_id, const std::string& name, TableInfo& table) {
    auto result = Query(sql::kGetTable, {Number(schema_id), Text(name)});
    return ReadSingleTableRow(result, table);
  }

  bool ReadTableById(int64_t table_id, TableInfo& table) {
    auto result = Query(sql::kGetTableById, {Number(table_id)});
    return ReadSingleTableRow(result, table);
  }

  bool RenameRow(int64_t table_id, const std::string& name, int64_t expected_version) {
    auto result = Query(sql::kRenameTable, {Text(name), Text(NowIso8601()), Number(table_id),
                                            Number(expected_version)});
    return result.ChangedRow("rename table");
  }

  PgResult Run(const std::string& sql, const ParamList* parameters, bool allow_duplicate,
               std::string_view operation = {}) {
    const auto broken = BrokenReason();
    if (!broken.empty()) {
      throw MetadataError(broken);
    }
    PGresult* result = nullptr;
    if (parameters == nullptr) {
      result = PQexec(Conn(), sql.c_str());
    } else {
      std::vector<const char*> values;
      values.reserve(parameters->size());
      for (const auto& parameter : *parameters) {
        values.push_back(parameter.has_value() ? parameter->c_str() : nullptr);
      }
      result = PQexecParams(Conn(), sql.c_str(), static_cast<int>(values.size()), nullptr,
                            values.empty() ? nullptr : values.data(), nullptr, nullptr, 0);
    }
    if (result == nullptr) {
      throw MetadataError(StatementFailurePrefix(operation) + PgErrorText(PQerrorMessage(Conn())));
    }
    PgResult wrapped(result);
    const auto status = PQresultStatus(result);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK &&
        !(allow_duplicate && wrapped.IsDuplicate())) {
      throw MetadataError(StatementFailurePrefix(operation) + wrapped.Error());
    }
    return wrapped;
  }

  bool ColumnPresent(const char* table, const char* column) {
    auto result = Query(sql::kProbeColumn, {Text(table), Text(column)});
    return result.Rows() > 0;
  }

  bool ReadIndex(const std::string& name, IndexInfo& index) {
    auto result = Query(sql::kGetIndex, {Text(name)});
    return ReadSingleIndexRow(result, index);
  }

  bool ReadFunction(const std::string& name, FunctionInfo& result) {
    auto statement = Query(sql::kGetFunction, {Text(name)});
    return ReadSingleFunctionRow(statement, result);
  }

  PgResult Query(const std::string& sql, const ParamList& parameters) {
    return Run(sql, &parameters, false);
  }

  void Execute(const std::string& sql) {
    Run(sql, nullptr, false);
  }

  int64_t CountRow(const std::string& sql) {
    auto result = Query(sql, {});
    return result.Rows() == 0 ? 0 : result.Int64At(0, 0, "a row count");
  }

  struct ConnectionSlot {
    PGconn* handle = nullptr;
    bool leased = false;
  };

  struct ActiveConnection {
    PostgresMetadataStore* store = nullptr;
    ConnectionSlot* slot = nullptr;
  };

  static ActiveConnection& Active() {
    static thread_local ActiveConnection active;
    return active;
  }

  class ScopedConnection {
  public:
    ScopedConnection(PostgresMetadataStore* store, ConnectionSlot* slot)
        : store_(store), slot_(slot) {
      auto& active = Active();
      previous_store_ = active.store;
      previous_slot_ = active.slot;
      active.store = store;
      active.slot = slot;
    }
    ScopedConnection(const ScopedConnection&) = delete;
    ScopedConnection& operator=(const ScopedConnection&) = delete;
    ScopedConnection(ScopedConnection&& other) noexcept
        : store_(other.store_),
          slot_(other.slot_),
          previous_store_(other.previous_store_),
          previous_slot_(other.previous_slot_) {
      other.slot_ = nullptr;
    }
    ScopedConnection& operator=(ScopedConnection&&) = delete;
    ~ScopedConnection() {
      if (slot_ != nullptr) {
        auto& active = Active();
        active.store = previous_store_;
        active.slot = previous_slot_;
        store_->Return(slot_);
      }
    }

    [[nodiscard]] PGconn* Get() const {
      return slot_->handle;
    }

    [[nodiscard]] ConnectionSlot* Slot() const {
      return slot_;
    }

  private:
    PostgresMetadataStore* store_ = nullptr;
    ConnectionSlot* slot_ = nullptr;
    PostgresMetadataStore* previous_store_ = nullptr;
    ConnectionSlot* previous_slot_ = nullptr;
  };

  static PGconn* ConnectFirst(const std::string& dsn) {
    PGconn* const handle = PQconnectdb(dsn.c_str());
    PQsetNoticeProcessor(handle, [](void*, const char*) {}, nullptr);
    if (handle == nullptr || PQstatus(handle) != CONNECTION_OK) {
      const std::string message =
          handle != nullptr ? PgErrorText(PQerrorMessage(handle)) : "out of memory";
      if (handle != nullptr) {
        PQfinish(handle);
      }
      throw MetadataError("metadata: cannot connect to PostgreSQL: " + message);
    }
    PGresult* const setup =
        PQexec(handle, "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED");
    const bool setup_ok = setup != nullptr && PQresultStatus(setup) == PGRES_COMMAND_OK;
    std::string setup_error;
    if (!setup_ok) {
      setup_error = setup != nullptr ? PgErrorText(PQresultErrorMessage(setup))
                                     : PgErrorText(PQerrorMessage(handle));
    }
    if (setup != nullptr) {
      PQclear(setup);
    }
    if (!setup_ok) {
      PQfinish(handle);
      throw MetadataError("metadata: cannot set the PostgreSQL transaction isolation level: " +
                          setup_error);
    }
    return handle;
  }

  ScopedConnection Acquire() {
    ConnectionSlot* selected = nullptr;
    {
      std::unique_lock<std::mutex> lock(pool_mutex_);
      while (selected == nullptr) {
        const auto broken = BrokenReason();
        if (!broken.empty()) {
          throw MetadataError(broken);
        }
        for (auto& slot : connections_) {
          if (!slot->leased) {
            slot->leased = true;
            selected = slot.get();
            break;
          }
        }
        if (selected == nullptr) {
          pool_available_.wait(lock);
        }
      }
    }
    if (selected == nullptr) {
      throw MetadataError("metadata: connection pool yielded no connection slot");
    }
    if (selected->handle == nullptr) {
      try {
        selected->handle = ConnectFirst(dsn_);
      } catch (...) {
        {
          std::lock_guard<std::mutex> const guard(pool_mutex_);
          selected->leased = false;
          pool_available_.notify_all();
        }
        throw;
      }
    }
    return {this, selected};
  }

  void Return(ConnectionSlot* slot) {
    std::lock_guard<std::mutex> const guard(pool_mutex_);
    slot->leased = false;
    pool_available_.notify_all();
  }

  std::mutex pool_mutex_;
  std::condition_variable pool_available_;
  std::vector<std::unique_ptr<ConnectionSlot>> connections_;
  std::string dsn_;
  mutable std::mutex broken_mutex_;
  std::string broken_reason_;
  bool session_transaction_ = false;

  [[nodiscard]] std::string BrokenReason() const {
    std::lock_guard<std::mutex> const guard(broken_mutex_);
    return broken_reason_;
  }

  void SetBrokenReason(const std::string& reason) {
    std::lock_guard<std::mutex> const guard(broken_mutex_);
    broken_reason_ = reason;
  }
};

}

std::unique_ptr<MetadataStore> CreatePostgresMetadataStore(const MetadataConfig& config) {
  return std::make_unique<PostgresMetadataStore>(config);
}

}
