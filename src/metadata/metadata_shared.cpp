#include "detail/metadata_shared.hpp"
#include "hyleon/metadata/metadata_counters.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstdint>
#include <string>

namespace hyleon::metadata {

namespace {

struct CountingTarget {
  thread_local static MetadataStatementCountsBucket* active;
};

thread_local MetadataStatementCountsBucket* CountingTarget::active = nullptr;

MetadataStatementCountsBucket& shared_counts() {
  static MetadataStatementCountsBucket counts;
  return counts;
}

MetadataStatementCountsBucket* counting() {
  return CountingTarget::active;
}

}

void MetadataStatementCountsBucket::AddStatements(int64_t count) {
  statements_ += count;
}

void MetadataStatementCountsBucket::AddPrepares(int64_t count) {
  prepares_ += count;
}

void MetadataStatementCountsBucket::AddReuse(int64_t count) {
  reuse_ += count;
}

void MetadataStatementCountsBucket::Clear() {
  statements_ = 0;
  prepares_ = 0;
  reuse_ = 0;
}

MetadataStatementCounts MetadataStatementCountsBucket::Read() const {
  MetadataStatementCounts snapshot;
  snapshot.statements = statements_;
  snapshot.prepares = prepares_;
  snapshot.reuse = reuse_;
  return snapshot;
}

void NoteStatementPrepared() {
  MetadataStatementCountsBucket* const target = counting();
  if (target != nullptr) {
    target->AddStatements(1);
    target->AddPrepares(1);
  }
}

void NoteStatementExecuted(bool reused) {
  MetadataStatementCountsBucket* const target = counting();
  if (target == nullptr) {
    return;
  }
  if (reused) {
    target->AddReuse(1);
    return;
  }
  target->AddStatements(1);
}

const SchemaInfo* CatalogTree::FindSchema(const std::string& name) const {
  for (const auto& schema : schemas) {
    if (schema.name == name) {
      return &schema;
    }
  }
  return nullptr;
}

const TableInfo* CatalogTree::FindTable(int64_t schema_id, const std::string& name) const {
  for (const auto& table : tables) {
    if (table.schema_id == schema_id && table.name == name) {
      return &table;
    }
  }
  return nullptr;
}

bool ResolveCatalogTable(MetadataStore& store, const std::string& catalog_name,
                         const std::string& schema_name, const std::string& table_name,
                         ResolvedTableEntry& result) {
  if (!store.GetCatalog(catalog_name, result.catalog)) {
    return false;
  }
  if (!store.GetSchema(result.catalog.id, schema_name, result.schema)) {
    return false;
  }
  return store.GetTable(result.schema.id, table_name, result.table);
}

bool ResolveTableById(MetadataStore& store, int64_t table_id, ResolvedTableEntry& result) {
  if (!store.GetTableById(table_id, result.table)) {
    return false;
  }
  if (!store.GetSchemaById(result.table.schema_id, result.schema)) {
    return false;
  }
  return store.GetCatalogById(result.schema.catalog_id, result.catalog);
}

void MetadataStatementCounters::Enable() {
  Reset();
  CountingTarget::active = &shared_counts();
}

void MetadataStatementCounters::Reset() {
  shared_counts().Clear();
}

MetadataStatementCounts MetadataStatementCounters::Read() {
  return shared_counts().Read();
}

}
