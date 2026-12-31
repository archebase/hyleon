#pragma once

#include <bit>
#include <cstdint>
#include <string>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hyleon/common/detail/internal_names.hpp"
using namespace ::hyleon::common;

namespace hyleon::common {
using namespace ::duckdb;

inline std::string CatalogName(duckdb::DatabaseInstance& db) {
  return "__hyleon_internal_" + std::to_string(std::bit_cast<std::uintptr_t>(&db));
}

inline duckdb::Catalog& HelperCatalog(duckdb::DatabaseInstance& db) {
  auto& manager = duckdb::DatabaseManager::Get(db);
  auto database = manager.GetDatabase(duckdb::Identifier(kHelperCatalogName));
  if (!database) {
    throw duckdb::InternalException("internal helper catalog is not attached");
  }
  return database->GetCatalog();
}

inline void EnsureHiddenCatalog(duckdb::DatabaseInstance& db, const std::string& name) {
  auto& manager = duckdb::DatabaseManager::Get(db);
  if (manager.GetDatabase(duckdb::Identifier(name))) {
    return;
  }
  auto connection = duckdb::Connection::CreateInternal(db);
  auto result =
      connection.Query("ATTACH ':memory:' AS \"" + name + "\" (HIDDEN true, READ_ONLY false)");
  if (result->HasError()) {
    throw duckdb::IOException(result->GetError());
  }
}

template <class INFO>
inline void RegisterHelperFunction(duckdb::DatabaseInstance& db, INFO& info,
                                   const std::string& name) {
  info.SetQualifiedName(duckdb::QualifiedName(duckdb::Identifier(kHelperCatalogName),
                                              duckdb::Identifier(kHelperSchemaName),
                                              duckdb::Identifier(name)));
  info.temporary = false;
  info.internal = false;
  info.on_conflict = duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  auto transaction = duckdb::CatalogTransaction::GetSystemTransaction(db);
  HelperCatalog(db).CreateFunction(transaction, info);
}

}  // namespace ::hyleon::common
