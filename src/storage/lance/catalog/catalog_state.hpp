#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"
#include "duckdb/transaction/transaction.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

using namespace duckdb::hyleon::storage::lance::transaction;

transaction_t TransactionId(const Transaction& transaction);
transaction_t TransactionId(ClientContext& context, Catalog& catalog);

struct LanceDirectoryNamespaceConfig {
  string root;
  vector<string> option_keys;
  vector<string> option_values;
  bool names_captured = false;
  vector<string> captured_names;
};

struct LanceRestNamespaceConfig {
  LanceNamespaceEndpointOptions endpoint_options;
  string namespace_id;
};

struct LanceRestTableId {
  string table_id;
  bool exists = false;
};

struct LanceRestNamespaceCreateOutcome {
  string table_id;
  LanceNamespaceTableDescription description;
};

struct LanceNamespaceTableDataset {
  string table_name;
  string dataset_path;
};

struct PendingCatalogDrop {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string name;
};

struct PendingCatalogAlter {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string name;
  unique_ptr<CatalogEntry> entry;
};

struct PendingCatalogRename {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string old_name;
  string new_name;
  unique_ptr<CatalogEntry> entry;
};

struct PendingSchemaDrop {
  Catalog* catalog = nullptr;
  string name;
};

struct PendingCatalogCreate {
  int64_t schema_id = 0;
  string name;
  CatalogEntry* entry = nullptr;
};

struct PendingSchemaCreate {
  string name;
  SchemaCatalogEntry* entry = nullptr;
};

struct PendingCatalogLookup {
  int64_t schema_id = 0;
  const string* name = nullptr;
  bool by_new_name = false;
};

struct PendingSchemaLookup {
  const string* name = nullptr;
};

inline PendingCatalogLookup LookupCatalogName(int64_t schema_id, const string& name,
                                              bool by_new_name = false) {
  return {schema_id, &name, by_new_name};
}

inline PendingSchemaLookup LookupSchemaName(const string& name) {
  return {&name};
}

template <class ENTRY>
bool PendingEntryMatches(const ENTRY& entry, const PendingCatalogLookup& lookup) {
  if (entry.schema_id != lookup.schema_id) {
    return false;
  }
  if (lookup.name == nullptr) {
    return true;
  }
  if constexpr (std::is_same_v<ENTRY, PendingCatalogRename>) {
    return (lookup.by_new_name ? entry.new_name : entry.old_name) == *lookup.name;
  } else {
    return entry.name == *lookup.name;
  }
}

template <class ENTRY>
bool PendingEntryMatches(const ENTRY& entry, const PendingSchemaLookup& lookup) {
  return lookup.name == nullptr || entry.name == *lookup.name;
}

inline CatalogEntry* PendingEntryRawPointer(const PendingCatalogAlter& entry) {
  return entry.entry.get();
}

inline CatalogEntry* PendingEntryRawPointer(const PendingCatalogRename& entry) {
  return entry.entry.get();
}

inline CatalogEntry* PendingEntryRawPointer(const PendingCatalogCreate& entry) {
  return entry.entry;
}

inline SchemaCatalogEntry* PendingEntryRawPointer(const PendingSchemaCreate& entry) {
  return entry.entry;
}

template <class ENTRY>
PendingTransactionEntries<ENTRY>& PendingEntries() {
  static PendingTransactionEntries<ENTRY> state;
  return state;
}

template <class ENTRY>
void RecordPendingEntry(transaction_t txid, ENTRY entry) {
  PendingEntries<ENTRY>().Record(txid, std::move(entry));
}

template <class ENTRY>
vector<ENTRY> TakePendingEntries(transaction_t txid) {
  return PendingEntries<ENTRY>().Take(txid);
}

template <class ENTRY>
void ClearPendingEntries(transaction_t txid) {
  PendingEntries<ENTRY>().Clear(txid);
}

template <class ENTRY, class LOOKUP>
bool AnyPendingEntry(transaction_t txid, const LOOKUP& lookup) {
  return PendingEntries<ENTRY>().AnyOf(
      txid, [&](const ENTRY& entry) { return PendingEntryMatches(entry, lookup); });
}

template <class ENTRY, class LOOKUP>
auto FindPendingEntry(transaction_t txid, const LOOKUP& lookup) {
  using EntryPointer = decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()));
  return PendingEntries<ENTRY>().Visit(txid, [&](const vector<ENTRY>& entries) -> EntryPointer {
    for (const auto& entry : entries) {
      if (PendingEntryMatches(entry, lookup)) {
        return PendingEntryRawPointer(entry);
      }
    }
    return nullptr;
  });
}

template <class ENTRY, class LOOKUP>
vector<decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()))> ListPendingEntries(
    transaction_t txid, const LOOKUP& lookup) {
  using EntryPointer = decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()));
  return PendingEntries<ENTRY>().Visit(txid, [&](const vector<ENTRY>& entries) {
    vector<EntryPointer> out;
    for (const auto& entry : entries) {
      if (PendingEntryMatches(entry, lookup)) {
        out.push_back(PendingEntryRawPointer(entry));
      }
    }
    return out;
  });
}

inline void ClearAllPendingCatalogEntries(transaction_t txid) {
  ClearPendingEntries<PendingCatalogDrop>(txid);
  ClearPendingEntries<PendingCatalogAlter>(txid);
  ClearPendingEntries<PendingCatalogRename>(txid);
  ClearPendingEntries<PendingCatalogCreate>(txid);
  ClearPendingEntries<PendingSchemaDrop>(txid);
  ClearPendingEntries<PendingSchemaCreate>(txid);
}

struct LanceCreateTableSetup {
  string dataset_path;
  vector<string> option_keys;
  vector<string> option_values;
  bool replaced_dataset = false;
  string registry_table_name;
  string registry_location;
  bool registry_replaces_row = false;
};

struct LanceCreateTableAsTarget {
  string registry_location;
  string dataset_path;
  bool prune_replaced_versions = false;
  bool registry_row_exists = false;
  bool registry_backed = false;
};

enum class LanceCreateTableAsOutcome : std::uint8_t { CONTINUE, ReturnEmpty };

class LanceCatalog;

}  // namespace duckdb::hyleon::storage::lance::catalog
