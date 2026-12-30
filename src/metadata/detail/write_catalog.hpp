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
  switch (backend.ExecuteWrite("create catalog", detail::kInsertCatalog, params)) {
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
    outcome = backend.ExecuteWrite("drop catalog", detail::kDeleteCatalog,
                                   {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog indexes", detail::kDeleteCatalogIndexes,
                         {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog tables", detail::kDeleteCatalogTables,
                         {ParamText(now), ParamText(name)});
    backend.ExecuteWrite("drop catalog schemas", detail::kDeleteCatalogSchemas,
                         {ParamText(now), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      CloseIndexVersionsForCatalog(backend, name, tsn);
    }
  });
  return ClassifyWriteOrAbsent(backend, outcome, "drop catalog '" + name + "'",
                               detail::kProbeCatalog, detail::kProbeCatalogDropped,
                               {ParamText(name)});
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
      outcome = backend.ExecuteWrite("restore catalog", detail::kRestoreCatalog,
                                     {ParamText(restored), ParamText(now), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      backend.ExecuteWrite("restore catalog schemas", detail::kRestoreCatalogSchemas,
                           {ParamText(now), ParamText(restored)});
      backend.ExecuteWrite("restore catalog tables", detail::kRestoreCatalogTables,
                           {ParamText(now), ParamText(restored)});
      if (backend.ExecuteWrite("restore catalog indexes", detail::kRestoreCatalogIndexes,
                               {ParamText(now), ParamText(restored)}) ==
          MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      RecordIndexVersionsForCatalog(backend, restored, backend.NextCommitTsn());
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
      return ClassifyNothingWritten(backend, detail::kProbeCatalog, detail::kProbeCatalogDropped,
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
                       backend.ExecuteWrite("begin purge catalog", detail::kBeginPurgeCatalog,
                                            {ParamText(now), ParamText(now), ParamText(name)}),
                       "begin purging catalog '" + name + "'", detail::kProbeCatalogDropped,
                       {ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::PurgeCatalog(Backend& backend, const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("purge catalog privileges", detail::kPurgeCatalogPrivileges,
                         {ParamText(name)});
    backend.ExecuteWrite("purge catalog statistics", detail::kPurgeCatalogStatistics,
                         {ParamText(name)});
    backend.ExecuteWrite("purge catalog indexes", detail::kPurgeCatalogIndexes, {ParamText(name)});
    backend.ExecuteWrite("purge catalog tables", detail::kPurgeCatalogTables, {ParamText(name)});
    backend.ExecuteWrite("purge catalog schemas", detail::kPurgeCatalogSchemas, {ParamText(name)});
    outcome = backend.ExecuteWrite("purge catalog", detail::kPurgeCatalog, {ParamText(name)});
  });
  return ClassifyWrite(backend, outcome, "purge catalog '" + name + "'",
                       detail::kProbeCatalogDropped, {ParamText(name)});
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
    outcome = backend.ExecuteWrite("create schema", detail::kInsertSchema, params);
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
    outcome = backend.ExecuteWrite("drop schema", detail::kDeleteSchema,
                                   {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("drop schema indexes", detail::kDeleteSchemaIndexes,
                         {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("drop schema tables", detail::kDeleteSchemaTables,
                         {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      CloseSchemaVersions(backend, catalog_id, name, tsn);
      CloseIndexVersionsForSchema(backend, catalog_id, name, tsn);
    }
  });
  return ClassifyWriteOrAbsent(backend, outcome, "drop schema '" + name + "'", detail::kProbeSchema,
                               detail::kProbeSchemaDropped,
                               {ParamNumber(catalog_id), ParamText(name)});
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
          "restore schema", detail::kRestoreSchema,
          {ParamText(restored), ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      backend.ExecuteWrite("restore schema tables", detail::kRestoreSchemaTables,
                           {ParamText(now), ParamNumber(catalog_id), ParamText(restored)});
      if (backend.ExecuteWrite("restore schema indexes", detail::kRestoreSchemaIndexes,
                               {ParamText(now), ParamNumber(catalog_id), ParamText(restored)}) ==
          MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      const auto tsn = backend.NextCommitTsn();
      RecordSchemaVersion(backend, catalog_id, restored, tsn);
      (void)backend.ExecuteWrite("restore schema table versions",
                                 detail::kObjectVersionInsertSchemaTablesByName,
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
      return ClassifyNothingWritten(backend, detail::kProbeSchema, detail::kProbeSchemaDropped,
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
                       backend.ExecuteWrite("begin purge schema", detail::kBeginPurgeSchema,
                                            {ParamText(now), ParamText(now),
                                             ParamNumber(catalog_id), ParamText(name)}),
                       "begin purging schema '" + name + "'", detail::kProbeSchemaDropped,
                       {ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::PurgeSchema(Backend& backend, int64_t catalog_id,
                                                 const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("purge schema privileges", detail::kPurgeSchemaPrivileges,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema statistics", detail::kPurgeSchemaStatistics,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema indexes", detail::kPurgeSchemaIndexes,
                         {ParamNumber(catalog_id), ParamText(name)});
    backend.ExecuteWrite("purge schema tables", detail::kPurgeSchemaTables,
                         {ParamNumber(catalog_id), ParamText(name)});
    outcome = backend.ExecuteWrite("purge schema", detail::kPurgeSchema,
                                   {ParamNumber(catalog_id), ParamText(name)});
  });
  return ClassifyWrite(backend, outcome, "purge schema '" + name + "'", detail::kProbeSchemaDropped,
                       {ParamNumber(catalog_id), ParamText(name)});
}

}
