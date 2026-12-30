#pragma once

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>
#include <string>
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace hyleon::testing {

inline void PublishExternalDatasetVersion(
    duckdb::Connection& connection, const std::string& catalog_name, const std::string& schema_name,
    const std::string& table_name, const std::string& dataset_path, int64_t dataset_version) {
  auto& store = duckdb::hyleon::storage::lance::sql::GetMetadataStore(*connection.context);
  ::hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog(catalog_name, catalog));
  ::hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, schema_name, schema));
  ::hyleon::metadata::TableInfo table;
  REQUIRE(store.GetTable(schema.id, table_name, table));
  const int64_t snapshot = store.CurrentCommitTsn();
  int64_t base_version = 0;
  if (!store.VisibleDatasetVersion(table.id, snapshot, base_version)) {
    base_version = table.dataset_version;
  }
  if (base_version == dataset_version) {
    return;
  }
  ::hyleon::metadata::TransactionParticipant participant;
  participant.table_id = table.id;
  participant.base_version = base_version;
  participant.new_version = dataset_version;
  participant.path = dataset_path;
  participant.write_mode = "base_write";
  const std::string txid =
      "test-external-" + std::to_string(table.id) + "-" + std::to_string(dataset_version);
  store.PrepareTransaction(txid, snapshot, {participant});
  try {
    (void)store.CommitPreparedTransaction(txid, {participant}, {});
  } catch (...) {
    store.AbortPreparedTransaction(txid);
    throw;
  }
}

}
