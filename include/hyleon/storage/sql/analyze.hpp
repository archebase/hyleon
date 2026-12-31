#pragma once

#include <string>

#include "duckdb.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::Identifier;
using duckdb::QualifiedName;
using duckdb::TableFunction;

struct ResolvedTableName {
  Identifier catalog;
  Identifier schema;
  Identifier table;

  [[nodiscard]] std::string Text() const;
};

ResolvedTableName ResolveTableName(ClientContext& context, const QualifiedName& name);
TableFunction HyleonInternalAnalyzeTableFunction();
void InitializeHyleonAnalyzePlan();

}
