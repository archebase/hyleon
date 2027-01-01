#include "../detail/ddl.hpp"
#include "../detail/metadata_duckdb_store.hpp"
#include "format.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "sql_catalog.hpp"
#include "sql_index.hpp"
#include "sql_metadata.hpp"
#include "write_core.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace ::hyleon::metadata;

namespace hyleon::metadata {

int64_t DuckdbMetadataStore::Initialize() {
  const auto lease = Acquire();
  auto read_registry = [this]() {
    return ReadMetadataRegistryState(
        [this](const char* statement_text) { return CountRows(statement_text); },
        [this] {
          DuckStatement version(Slot(), kSelectMetadataVersion);
          Require(version, "read the metadata schema version");
          return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                     : version.Int64At(0, 0, "the metadata schema version");
        });
  };
  MetadataRegistryState registry = read_registry();
  ReadLegacyMetadataRegistryState(
      registry, [this](const char* statement_text) { return CountRows(statement_text); },
      [this] {
        DuckStatement version(Slot(), kSelectLegacyMetadataVersion);
        Require(version, "read the legacy metadata schema version");
        return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                   : version.Int64At(0, 0, "the legacy metadata schema version");
      });
  CheckMetadataRegistryVersion(registry);
  if (registry.legacy_table_count > 0) {
    auto table_exists = [this](const char* table) {
      const std::string statement = LegacyTableExistsStatement(table);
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
    DuckStatement insert(Slot(), kInsertMetadataVersion);
    insert.BindInt64(1, kMetadataSchemaVersion);
    insert.BindText(2, NowIso8601());
    Require(insert, "record the metadata schema version");
  } else if (registry.recorded_version < kMetadataSchemaVersion) {
    DuckStatement migrate(Slot(), kUpdateMetadataVersion);
    migrate.BindInt64(1, kMetadataSchemaVersion);
    migrate.BindText(2, NowIso8601());
    Require(migrate, "migrate the metadata schema version");
  }
  Execute(kSeedIndexVersions);
  return previous_version;
}

bool DuckdbMetadataStore::RenameRow(int64_t table_id, const std::string& name,
                                    int64_t expected_version) {
  DuckStatement statement(Slot(), kRenameTable);
  statement.BindText(1, name);
  statement.BindText(2, NowIso8601());
  statement.BindInt64(3, table_id);
  statement.BindInt64(4, expected_version);
  Require(statement, "rename table");
  return statement.ChangedRow("rename table");
}

bool DuckdbMetadataStore::ColumnPresent(const char* table, const char* column) {
  DuckStatement statement(Slot(), kProbeColumn);
  statement.BindText(1, table);
  statement.BindText(2, column);
  Require(statement, "inspect a metadata column");
  const bool present = statement.Rows() > 0;
  return present;
}

void DuckdbMetadataStore::Require(DuckStatement& statement, std::string_view operation) {
  if (statement.Run()) {
    return;
  }
  throw MetadataError("metadata: cannot " + std::string(operation) + ": " + statement.Error());
}

DuckStatement DuckdbMetadataStore::Read(const char* statement, const MetadataParams& params,
                                        std::string_view operation) {
  DuckStatement prepared(Slot(), statement);
  BindParams(prepared, params);
  Require(prepared, operation);
  return prepared;
}

MetadataWriteOutcome DuckdbMetadataStore::ExecuteWrite(std::string_view operation,
                                                       const char* statement,
                                                       const MetadataParams& params) {
  const bool in_transaction = TransactionOpen();
  DuckStatement prepared(Slot(), statement);
  BindParams(prepared, params);
  if (!prepared.Run()) {
    const bool duplicate = prepared.IsDuplicate();
    const std::string error = prepared.Error();
    if (duplicate) {
      if (in_transaction) {
        transaction_poisoned_ = true;
      }
      return MetadataWriteOutcome::Duplicate;
    }
    if (in_transaction) {
      transaction_poisoned_ = true;
    }
    throw MetadataError("metadata: cannot " + std::string(operation) + ": " + error);
  }
  if (in_transaction) {
    transaction_written_ = true;
  }
  const bool changed = prepared.ChangedRow(std::string(operation));
  return changed ? MetadataWriteOutcome::Changed : MetadataWriteOutcome::Unchanged;
}

bool DuckdbMetadataStore::ReadExists(const char* probe, const MetadataParams& params,
                                     std::string_view operation) {
  DuckStatement statement(Slot(), probe);
  BindParams(statement, params);
  Require(statement, operation);
  const bool present = statement.Rows() > 0;
  return present;
}

void DuckdbMetadataStore::BindParams(DuckStatement& statement, const MetadataParams& params) {
  for (std::size_t index = 0; index < params.size(); index++) {
    const auto& parameter = params[index];
    const auto position = static_cast<int64_t>(index) + 1;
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

void DuckdbMetadataStore::Execute(const std::string& statement_text) {
  std::string failure;
  if (TryExecute(statement_text, failure)) {
    return;
  }
  throw MetadataError("metadata: statement failed: " + failure);
}

int64_t DuckdbMetadataStore::CountRows(const char* statement_text) {
  DuckStatement statement(Slot(), statement_text);
  Require(statement, "inspect the metadata registry");
  const int64_t count = statement.Rows() == 0 ? 0 : statement.Int64At(0, 0, "a row count");
  return count;
}

}
