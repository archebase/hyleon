#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
WriteResult MetadataWrites<Backend>::CreateCatalog(Backend& backend, const std::string& name,
                                                   const std::string& location,
                                                   CatalogStorage storage,
                                                   CatalogOwnership ownership,
                                                   const std::string& endpoint,
                                                   CatalogInfo& catalog, int64_t owner_id) {
  const auto now = NowIso8601();
  const MetadataParams params{ParamText(name),
                              ParamText(location),
                              ParamText(std::string(NameOf(storage))),
                              ParamText(std::string(NameOf(ownership))),
                              ParamText(endpoint),
                              ParamText(now),
                              ParamNumber(owner_id)};
  catalog = CatalogInfo();
  switch (backend.ExecuteWrite("create catalog", kInsertCatalog, params)) {
    case MetadataWriteOutcome::Duplicate:
      return WriteResult::Duplicate;
    case MetadataWriteOutcome::Changed:
    case MetadataWriteOutcome::Unchanged:
      break;
  }
  if (!backend.ReadCatalog(name, catalog)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DropCatalog(Backend& backend, const std::string& name) {
  const auto now = NowIso8601();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    MetadataWrites<Backend>::RequireNoRow(backend, kTransactionActiveParticipantInCatalog,
                                          {ParamText(name)}, "check active participant");
    outcome =
        backend.ExecuteWrite("drop catalog", kDeleteCatalog, {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog indexes", kDeleteCatalogIndexes,
                         {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog tables", kDeleteCatalogTables,
                         {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog schemas", kDeleteCatalogSchemas,
                         {ParamText(now), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      CloseIndexVersionsForCatalog(backend, name, tsn);
      (void)backend.ExecuteWrite("close dropped catalog schema versions",
                                 kObjectVersionCloseCatalogSchemas,
                                 {ParamNumber(tsn), ParamText(name)});
      (void)backend.ExecuteWrite("close dropped catalog table versions",
                                 kObjectVersionCloseCatalogTables,
                                 {ParamNumber(tsn), ParamText(name)});
    }
  });
  return ClassifyWriteOrAbsent(backend, outcome, "drop catalog '" + name + "'", kProbeCatalog,
                               kProbeCatalogDropped, {ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::RestoreCatalog(Backend& backend, const std::string& name,
                                                    const std::optional<std::string>& new_name,
                                                    CatalogInfo& catalog) {
  const std::string restored = new_name.value_or(name);
  const auto now = NowIso8601();
  catalog = CatalogInfo();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  try {
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("restore catalog", kRestoreCatalog,
                                     {ParamText(restored), ParamText(now), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      backend.ExecuteWrite("restore catalog schemas", kRestoreCatalogSchemas,
                           {ParamText(now), ParamText(restored)});
      backend.ExecuteWrite("restore catalog tables", kRestoreCatalogTables,
                           {ParamText(now), ParamText(restored)});
      if (backend.ExecuteWrite("restore catalog indexes", kRestoreCatalogIndexes,
                               {ParamText(now), ParamText(restored)}) ==
          MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      const auto tsn = backend.NextCommitTsn();
      RecordIndexVersionsForCatalog(backend, restored, tsn);
      (void)backend.ExecuteWrite("restore catalog schema versions",
                                 kObjectVersionInsertCatalogSchemas,
                                 {ParamNumber(tsn), ParamText(restored)});
      (void)backend.ExecuteWrite("restore catalog table versions",
                                 kObjectVersionInsertCatalogTables,
                                 {ParamNumber(tsn), ParamText(restored)});
    });
  } catch (const MetadataRestoreNameClash&) {
    return WriteResult::Duplicate;
  }
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      return WriteResult::Duplicate;
    case MetadataWriteOutcome::Changed:
      break;
    case MetadataWriteOutcome::Unchanged:
      return ClassifyNothingWritten(backend, kProbeCatalog, kProbeCatalogDropped,
                                    {ParamText(name)});
  }
  if (!backend.ReadCatalog(restored, catalog)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::BeginPurgeCatalog(Backend& backend, const std::string& name) {
  const auto now = NowIso8601();
  return ClassifyWrite(backend,
                       backend.ExecuteWrite("begin purge catalog", kBeginPurgeCatalog,
                                            {ParamText(now), ParamText(now), ParamText(name)}),
                       "begin purging catalog '" + name + "'", kProbeCatalogDropped,
                       {ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::PurgeCatalog(Backend& backend, const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("purge catalog privileges", kPurgeCatalogPrivileges, {ParamText(name)});
    backend.ExecuteWrite("purge catalog statistics", kPurgeCatalogStatistics, {ParamText(name)});
    backend.ExecuteWrite("purge catalog indexes", kPurgeCatalogIndexes, {ParamText(name)});
    backend.ExecuteWrite("purge catalog tables", kPurgeCatalogTables, {ParamText(name)});
    backend.ExecuteWrite("purge catalog schemas", kPurgeCatalogSchemas, {ParamText(name)});
    outcome = backend.ExecuteWrite("purge catalog", kPurgeCatalog, {ParamText(name)});
  });
  return ClassifyWrite(backend, outcome, "purge catalog '" + name + "'", kProbeCatalogDropped,
                       {ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::CreateSchema(Backend& backend, int64_t catalog_id,
                                                  const std::string& name,
                                                  const std::string& location, SchemaInfo& schema,
                                                  int64_t owner_id) {
  const auto now = NowIso8601();
  schema = SchemaInfo();
  const MetadataParams params{ParamNumber(catalog_id), ParamText(name), ParamText(location),
                              ParamText(now), ParamNumber(owner_id)};
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("create schema", kInsertSchema, params);
    if (outcome != MetadataWriteOutcome::Duplicate) {
      RecordSchemaVersion(backend, catalog_id, name, backend.NextCommitTsn());
    }
  });
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      return WriteResult::Duplicate;
    case MetadataWriteOutcome::Changed:
    case MetadataWriteOutcome::Unchanged:
      break;
  }
  if (!backend.ReadSchema(catalog_id, name, schema)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DropSchema(Backend& backend, int64_t catalog_id,
                                                const std::string& name) {
  const auto now = NowIso8601();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("drop schema", kDeleteSchema,
                                   {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("drop schema indexes", kDeleteSchemaIndexes,
                         {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("drop schema tables", kDeleteSchemaTables,
                         {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      CloseSchemaVersions(backend, catalog_id, name, tsn);
      CloseIndexVersionsForSchema(backend, catalog_id, name, tsn);
    }
  });
  return ClassifyWriteOrAbsent(backend, outcome, "drop schema '" + name + "'", kProbeSchema,
                               kProbeSchemaDropped, {ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::RestoreSchema(Backend& backend, int64_t catalog_id,
                                                   const std::string& name,
                                                   const std::optional<std::string>& new_name,
                                                   SchemaInfo& schema) {
  const std::string restored = new_name.value_or(name);
  const auto now = NowIso8601();
  schema = SchemaInfo();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  try {
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite(
          "restore schema", kRestoreSchema,
          {ParamText(restored), ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      backend.ExecuteWrite("restore schema tables", kRestoreSchemaTables,
                           {ParamText(now), ParamNumber(catalog_id), ParamText(restored)});
      if (backend.ExecuteWrite("restore schema indexes", kRestoreSchemaIndexes,
                               {ParamText(now), ParamNumber(catalog_id), ParamText(restored)}) ==
          MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      const auto tsn = backend.NextCommitTsn();
      RecordSchemaVersion(backend, catalog_id, restored, tsn);
      (void)backend.ExecuteWrite("restore schema table versions",
                                 kObjectVersionInsertSchemaTablesByName,
                                 {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(restored)});
      RecordIndexVersionsForSchema(backend, catalog_id, restored, tsn);
    });
  } catch (const MetadataRestoreNameClash&) {
    return WriteResult::Duplicate;
  }
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      return WriteResult::Duplicate;
    case MetadataWriteOutcome::Changed:
      break;
    case MetadataWriteOutcome::Unchanged:
      return ClassifyNothingWritten(backend, kProbeSchema, kProbeSchemaDropped,
                                    {ParamNumber(catalog_id), ParamText(name)});
  }
  if (!backend.ReadSchema(catalog_id, restored, schema)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::BeginPurgeSchema(Backend& backend, int64_t catalog_id,
                                                      const std::string& name) {
  const auto now = NowIso8601();
  return ClassifyWrite(backend,
                       backend.ExecuteWrite("begin purge schema", kBeginPurgeSchema,
                                            {ParamText(now), ParamText(now),
                                             ParamNumber(catalog_id), ParamText(name)}),
                       "begin purging schema '" + name + "'", kProbeSchemaDropped,
                       {ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::PurgeSchema(Backend& backend, int64_t catalog_id,
                                                 const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("purge schema privileges", kPurgeSchemaPrivileges,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema statistics", kPurgeSchemaStatistics,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema indexes", kPurgeSchemaIndexes,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema tables", kPurgeSchemaTables,
                         {ParamNumber(catalog_id), ParamText(name)});
    outcome = backend.ExecuteWrite("purge schema", kPurgeSchema,
                                   {ParamNumber(catalog_id), ParamText(name)});
  });
  return ClassifyWrite(backend, outcome, "purge schema '" + name + "'", kProbeSchemaDropped,
                       {ParamNumber(catalog_id), ParamText(name)});
}

}
