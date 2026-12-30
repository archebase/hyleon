#include <exception>
#include <utility>
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance {

namespace {

bool SameRowValues(const vector<Value>& first, const vector<Value>& second) {
  for (idx_t column = 0; column < first.size(); column++) {
    if (!Value::NotDistinctFrom(first[column], second[column])) {
      return false;
    }
  }
  return true;
}

bool SortedRowsHaveDuplicatePrimaryKey(QueryResultStream<ChunkFormat>& stream) {
  bool has_previous = false;
  vector<Value> previous;
  while (auto chunk = stream.Fetch()) {
    const idx_t column_count = chunk->ColumnCount();
    for (idx_t row = 0; row < chunk->size(); row++) {
      vector<Value> current;
      current.reserve(column_count);
      for (idx_t column = 0; column < column_count; column++) {
        current.push_back(chunk->GetValue(column, row));
      }
      if (has_previous && SameRowValues(previous, current)) {
        return true;
      }
      previous = std::move(current);
      has_previous = true;
    }
  }
  return false;
}

}

bool LancePrimaryKeyContainsDuplicates(ClientContext& context, const string& table_name,
                                       const vector<string>& primary_key_columns) {
  Connection connection(*context.db);
  string column_list;
  for (const auto& column : primary_key_columns) {
    if (!column_list.empty()) {
      column_list += ", ";
    }
    column_list += SQLQuotedIdentifier::ToString(column);
  }
  string query_error;
  try {
    auto handle = connection.Submit(
        "SELECT " + column_list + " FROM " + table_name + " ORDER BY " + column_list,
        ChunkFormat::BufferManaged());
    if (!handle) {
      query_error = "query submission returned no result";
    } else if (handle->HasError()) {
      query_error = handle->GetError();
    } else {
      QueryResultStream<ChunkFormat> stream(std::move(handle));
      if (SortedRowsHaveDuplicatePrimaryKey(stream)) {
        return true;
      }
      if (stream.HasError()) {
        query_error = stream.GetError();
      }
    }
  } catch (const std::exception& error) {
    query_error = error.what();
  }
  if (!query_error.empty()) {
    throw IOException("Failed to check duplicate primary key rows: %s", query_error);
  }
  return false;
}

void LanceEnableMemWalForTable(ClientContext& context, const string& catalog_name,
                               const string& schema_name, const string& table_name) {
  const string resolved_catalog =
      catalog_name.empty() ? LanceDefaultCatalogName(context) : catalog_name;
  LanceRegistryCatalog registry_catalog;
  if (TryReadLanceRegistryCatalog(context, resolved_catalog, registry_catalog) &&
      registry_catalog.storage == ::hyleon::metadata::CatalogStorage::Remote) {
    throw NotImplementedException("MemWAL migration is not supported for remote namespace tables");
  }
  auto& catalog = Catalog::GetCatalog(context, Identifier(resolved_catalog));
  string resolved_schema = schema_name;
  if (resolved_schema.empty()) {
    resolved_schema = LanceDefaultSchemaName(context, resolved_catalog);
  }
  auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(resolved_schema),
                                Identifier(table_name), OnEntryNotFound::THROW_EXCEPTION);
  auto* table = TryAsLanceTableEntry(*entry);
  if (table == nullptr) {
    throw CatalogException("Table %s.%s.%s is not a Lance table", resolved_catalog, resolved_schema,
                           table_name);
  }
  if (table->IsNamespaceBacked() && !table->NamespaceConfig().IsDirectory()) {
    throw NotImplementedException("MemWAL migration is not supported for remote namespace tables");
  }
  if (table->IsPartitioned()) {
    throw NotImplementedException("MemWAL migration is not supported for partitioned tables");
  }
  table->CheckCatalogWritable("ALTER TABLE ... ENABLE MEM_WAL");
  const auto primary_key_columns = LancePrimaryKeyColumns(table->GetConstraints());
  auto alter = LanceBeginTrackedTableAlter(context, *table);
  string display_uri;
  try {
    {
      const LanceDatasetHandle dataset = LanceOpenTableDataset(context, *table, display_uri);
      if (LanceDatasetMemWalEnabled(dataset.Handle())) {
        alter.Finish(context, table->DatasetUri());
        return;
      }
      if (!primary_key_columns.empty()) {
        const auto table_name_sql = SQLQuotedIdentifier::ToString(resolved_catalog) + "." +
                                    SQLQuotedIdentifier::ToString(resolved_schema) + "." +
                                    SQLQuotedIdentifier::ToString(table_name);
        if (LancePrimaryKeyContainsDuplicates(context, table_name_sql, primary_key_columns)) {
          throw CatalogException(
              "primary key column contains duplicate rows; resolve duplicates before enabling "
              "MemWAL");
        }
      }
      LancePersistConstraints(dataset.Handle(), table->GetConstraints());
      LanceInitializeMemWalForNewTable(dataset.Handle(), primary_key_columns);
    }
    alter.Finish(context, table->DatasetUri());
  } catch (...) {
    alter.Settle(context, table->DatasetUri());
    throw;
  }
  LanceInvalidateDatasetCacheForTable(context, *table);
}

}
