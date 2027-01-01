#include "../detail/ddl.hpp"
#include "../detail/metadata_postgres_store.hpp"
#include "../detail/transaction.hpp"
#include "failure.hpp"
#include "format.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "sql_catalog.hpp"
#include "sql_index.hpp"
#include "sql_metadata.hpp"
#include "write_core.hpp"

#include <libpq-fe.h>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::metadata {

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
  return {std::string(::hyleon::common::BoolText(value))};
}

int64_t PostgresMetadataStore::Initialize() {
  const auto lease = Acquire();
  auto read_registry = [this]() {
    return ReadMetadataRegistryState(
        [this](const std::string& statement) { return CountRow(statement); },
        [this] {
          auto version = Query(kSelectMetadataVersion, {});
          return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                     : version.Int64At(0, 0, "the metadata schema version");
        });
  };
  MetadataRegistryState registry = read_registry();
  ReadLegacyMetadataRegistryState(
      registry, [this](const std::string& statement) { return CountRow(statement); },
      [this] {
        auto version = Query(kSelectLegacyMetadataVersion, {});
        return version.Rows() == 0 ? kNoMetadataSchemaVersion
                                   : version.Int64At(0, 0, "the legacy metadata schema version");
      });
  CheckMetadataRegistryVersion(registry);
  if (registry.legacy_table_count > 0) {
    auto table_exists = [this](const char* table) {
      const std::string statement = LegacyTableExistsStatement(table);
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
    (void)Query(kInsertMetadataVersion, {Number(kMetadataSchemaVersion), Text(NowIso8601())});
  } else if (registry.recorded_version < kMetadataSchemaVersion) {
    (void)Query(kUpdateMetadataVersion, {Number(kMetadataSchemaVersion), Text(NowIso8601())});
  }
  (void)Query(kSeedIndexVersions, {});
  return previous_version;
}

PgResult PostgresMetadataStore::Read(const char* statement, const MetadataParams& params,
                                     std::string_view operation) {
  const auto parameters = Params(params);
  return Run(statement, &parameters, false, operation);
}

MetadataWriteOutcome PostgresMetadataStore::ExecuteWrite(std::string_view operation,
                                                         const char* statement,
                                                         const MetadataParams& params) {
  const bool in_transaction = TransactionState() == MetadataTransactionState::Active;
  const auto parameters = Params(params);
  const PgResult result = [&]() -> PgResult {
    try {
      return Run(statement, &parameters, true, operation);
    } catch (...) {
      if (in_transaction) {
        transaction_poisoned_ = true;
      }
      throw;
    }
  }();
  if (result.IsDuplicate()) {
    if (in_transaction) {
      transaction_poisoned_ = true;
    }
    return MetadataWriteOutcome::Duplicate;
  }
  if (in_transaction) {
    transaction_written_ = true;
  }
  return result.ChangedRow(std::string(operation)) ? MetadataWriteOutcome::Changed
                                                   : MetadataWriteOutcome::Unchanged;
}

bool PostgresMetadataStore::ReadExists(const char* probe, const MetadataParams& params,
                                       std::string_view operation) {
  const auto parameters = Params(params);
  auto result = Run(probe, &parameters, false, operation);
  return result.Rows() > 0;
}

std::optional<std::string> PostgresMetadataStore::CatalogIdArray(
    const std::vector<int64_t>& catalog_ids) {
  return {PostgresIntegerArray(catalog_ids)};
}

ParamList PostgresMetadataStore::Params(const MetadataParams& params) {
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

const char* PostgresMetadataStore::TransactionBeginStatement() {
  return "BEGIN ISOLATION LEVEL READ COMMITTED";
}

std::string PostgresMetadataStore::StatementFailurePrefix(std::string_view operation) {
  return operation.empty() ? std::string("metadata: statement failed: ")
                           : "metadata: cannot " + std::string(operation) + ": ";
}

bool PostgresMetadataStore::RenameRow(int64_t table_id, const std::string& name,
                                      int64_t expected_version) {
  auto result = Query(kRenameTable,
                      {Text(name), Text(NowIso8601()), Number(table_id), Number(expected_version)});
  return result.ChangedRow("rename table");
}

PgResult PostgresMetadataStore::Run(const std::string& sql, const ParamList* parameters,
                                    bool allow_duplicate, std::string_view operation) {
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

bool PostgresMetadataStore::ColumnPresent(const char* table, const char* column) {
  auto result = Query(kProbeColumn, {Text(table), Text(column)});
  return result.Rows() > 0;
}

PgResult PostgresMetadataStore::Query(const std::string& sql, const ParamList& parameters) {
  return Run(sql, &parameters, false);
}

void PostgresMetadataStore::Execute(const std::string& sql) {
  Run(sql, nullptr, false);
}

int64_t PostgresMetadataStore::CountRow(const std::string& sql) {
  auto result = Query(sql, {});
  return result.Rows() == 0 ? 0 : result.Int64At(0, 0, "a row count");
}

}
