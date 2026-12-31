#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace hyleon::sql {

using duckdb::DatabaseInstance;
using duckdb::ExtensionLoader;
using duckdb::ParserExtension;
using duckdb::ParserExtensionParseData;
using duckdb::TableFunction;
using duckdb::unique_ptr;

struct HyleonFunctionParseData final : public ParserExtensionParseData {
  bool drop = false;
  bool or_replace = false;
  bool if_not_exists = false;
  bool if_exists = false;
  std::string catalog;
  std::string schema;
  std::string name;
  std::string argument_types;
  std::string return_type;
  std::string library;
  std::string symbol;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override;
  [[nodiscard]] std::string ToString() const override;
};

ParserExtension HyleonFunctionParserExtension();
void InitializeHyleonFunctionPlan();

TableFunction HyleonCreateFunctionTableFunction();
TableFunction HyleonDropFunctionTableFunction();
void RegisterHyleonFunctionStatements(ExtensionLoader& loader);
void RegisterHyleonFunctionOptions(DatabaseInstance& db);

struct RestoreResult {
  idx_t restored = 0;
  idx_t disabled = 0;
  idx_t changed = 0;
  idx_t skipped = 0;
};

RestoreResult RestoreRegisteredFunctions(DatabaseInstance& db);

}
