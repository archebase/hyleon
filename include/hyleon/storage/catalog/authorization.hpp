#pragma once

#include <cstdint>
#include <string_view>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"

#include "hyleon/auth/access_control.hpp"
#include "hyleon/sql/operators/scan_bind_data.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::auth {}
using namespace hyleon::auth;
namespace hyleon::sql {}
using namespace hyleon::sql;

namespace hyleon::storage {
using namespace ::duckdb;

inline int64_t LanceAuthorizationTableId(ClientContext& context,
                                         const TableCatalogEntry* table_entry) {
  if (table_entry == nullptr) {
    return 0;
  }
  const auto* lance_entry = dynamic_cast<const LanceTableEntry*>(table_entry);
  if (lance_entry != nullptr && lance_entry->RegistryTableId() > 0) {
    return lance_entry->RegistryTableId();
  }
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::ResolvedTableEntry resolved;
  if (!::hyleon::metadata::ResolveCatalogTable(store,
                                               table_entry->catalog.GetName().GetIdentifierName(),
                                               table_entry->schema.name.GetIdentifierName(),
                                               table_entry->name.GetIdentifierName(), resolved)) {
    return 0;
  }
  return resolved.table.id;
}

inline void LanceAuthorizeTableId(ClientContext& context, int64_t table_id,
                                  std::string_view privilege, std::string_view action) {
  if (hyleon::auth::IsInternalSession(context)) {
    return;
  }
  if (table_id <= 0) {
    hyleon::auth::RequireSuperuser(context, action);
    return;
  }
  hyleon::auth::RequirePrivilege(context, "table", table_id, privilege, action);
}

inline void LanceAuthorizeScanRead(ClientContext& context, const LanceScanBindData& bind_data) {
  if (hyleon::auth::IsInternalSession(context)) {
    return;
  }
  const int64_t table_id = LanceAuthorizationTableId(context, bind_data.table_entry.get());
  LanceAuthorizeTableId(context, table_id, "SELECT", "SELECT");
}

inline void LanceAuthorizeTableWrite(ClientContext& context, const LanceTableEntry& table,
                                     std::string_view privilege, std::string_view action) {
  if (hyleon::auth::IsInternalSession(context)) {
    return;
  }
  int64_t table_id = table.RegistryTableId();
  if (table_id <= 0) {
    table_id = LanceAuthorizationTableId(context, &table);
  }
  LanceAuthorizeTableId(context, table_id, privilege, action);
}

}