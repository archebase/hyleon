#pragma once

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/failure/errors.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

inline constexpr int64_t kHyleonIndexOidBase = 2147483648LL;

inline bool IsHyleonIndexRelationOid(int64_t relation_oid) {
  return relation_oid >= kHyleonIndexOidBase;
}

inline int64_t HyleonIndexIdOfRelationOid(int64_t relation_oid) {
  return relation_oid - kHyleonIndexOidBase;
}

inline std::string RegistryOidExpression(const std::string& column) {
  return "CASE WHEN " + column + " < " + std::to_string(kHyleonIndexOidBase) + " THEN " + column +
         " ELSE (" + column + " % 2147483647) + 1 END";
}

inline void PrepareInternalEntry(duckdb::CreateInfo& info, duckdb::SchemaCatalogEntry& schema,
                                 const std::string& name) {
  info.SetQualifiedName(duckdb::QualifiedName(schema.ParentCatalog().GetName(), schema.name,
                                              duckdb::Identifier(name)));
  info.temporary = false;
  info.internal = true;
  info.on_conflict = duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
}

inline void CreatePgCatalogMacro(duckdb::CatalogTransaction transaction,
                                 duckdb::SchemaCatalogEntry& schema, const std::string& name,
                                 const std::string& definition) {
  const std::string qualified = ::hyleon::common::detail::QualifyHelperSql(definition);
  const duckdb::DefaultMacro macro{"pg_catalog", name.c_str(), qualified.c_str()};
  auto info = duckdb::DefaultFunctionGenerator::CreateInternalMacroInfo(macro);
  if (::hyleon::common::detail::IsHelperName(name)) {
    if (!transaction.db) {
      throw duckdb::InternalException("helper macro registration needs a database instance");
    }
    ::hyleon::common::detail::RegisterHelperFunction(*transaction.db, *info, name);
    return;
  }
  PrepareInternalEntry(*info, schema, name);
  schema.CreateFunction(transaction, *info);
}

inline void CreateInternalView(duckdb::CatalogTransaction transaction,
                               duckdb::SchemaCatalogEntry& schema, const std::string& name,
                               const std::string& select_sql) {
  const std::string qualified = ::hyleon::common::detail::QualifyHelperSql(select_sql);
  duckdb::CreateViewInfo info;
  PrepareInternalEntry(info, schema, name);
  info.sql = "CREATE VIEW " + schema.name.GetIdentifierName() + "." + name + " AS " + qualified;
  auto parser = duckdb::Parser::GetBuiltinParser();
  info.query = duckdb::CreateViewInfo::ParseSelect(parser, qualified);
  info.binding_mode = duckdb::CreateViewBindingMode::SKIP_BINDING;
  schema.CreateView(transaction, info);
}

template <class Label, class Body>
bool InstallPgCatalogEntries(duckdb::Connection& connection, const Label& label,
                             std::string_view fallback, std::string& error, const Body& body) {
  try {
    auto& context = *connection.context;
    auto transaction = duckdb::CatalogTransaction::GetSystemTransaction(
        duckdb::DatabaseInstance::GetDatabase(context));
    auto& catalog = duckdb::Catalog::GetSystemCatalog(context);
    auto& schema = catalog.GetSchema(transaction, duckdb::Identifier("pg_catalog"));
    return body(transaction, catalog, schema);
  } catch (const std::exception& exception) {
    RethrowIfFatal(exception, FailureGranularity::Row);
    error = std::string(label()) + ": " + DescribeFailure(exception, fallback).message;
    return false;
  } catch (...) {
    error = std::string(label()) + ": " + DescribeCaughtException(fallback).message;
    return false;
  }
}

}
