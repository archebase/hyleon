#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "hyleon/pgwire/catalog_display.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"

namespace hyleon::pgwire {

namespace detail {

std::string ReadDefaultDatabase(duckdb::DataChunk& args, duckdb::idx_t row);
std::optional<duckdb::Value> NullWhenNegative(int64_t value);
std::optional<duckdb::Value> NullWhenEmpty(const std::string& value);

constexpr const char* kRelationRegistryView = "__hyleon_relation_registry";
constexpr const char* kIndexRegistryView = "__hyleon_index_registry";

enum class RelationMetric : unsigned char { LiveBytes, TotalBytes, ReclaimableBytes, IndexBytes };

inline std::mutex& SourceMutex() {
  static std::mutex mutex;
  return mutex;
}

inline std::shared_ptr<CatalogDisplaySource>& SourceSlot() {
  static std::shared_ptr<CatalogDisplaySource> source;
  return source;
}

template <class VALUE>
class LoadedOnceCache {
public:
  template <class COMPUTE>
  const VALUE& LoadedOnce(COMPUTE compute) {
    const std::lock_guard<std::mutex> guard(lock_);
    if (!loaded_) {
      value_ = compute();
      loaded_ = true;
    }
    return value_;
  }

  void Clear() {
    const std::lock_guard<std::mutex> guard(lock_);
    value_.clear();
    loaded_ = false;
  }

private:
  std::mutex lock_;
  VALUE value_;
  bool loaded_ = false;
};

template <class KEY, class VALUE>
class QueryCache {
public:
  template <class COMPUTE>
  VALUE Get(const KEY& key, COMPUTE compute) {
    const std::lock_guard<std::mutex> guard(lock_);
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
      return found->second;
    }
    return entries_.emplace(key, compute()).first->second;
  }

  void Clear() {
    const std::lock_guard<std::mutex> guard(lock_);
    entries_.clear();
  }

private:
  std::mutex lock_;
  std::unordered_map<KEY, VALUE> entries_;
};

template <class VALUE>
class RelationCache {
public:
  template <class COMPUTE>
  VALUE ByOid(int64_t relation_oid, COMPUTE compute) {
    return by_oid_.Get(relation_oid, compute);
  }

  template <class COMPUTE>
  VALUE ByName(const std::string& relation_name, const std::string& default_database,
               COMPUTE compute) {
    return by_name_.Get(RelationKey(relation_name, default_database), compute);
  }

  void Clear() {
    by_oid_.Clear();
    by_name_.Clear();
  }

private:
  static std::string RelationKey(const std::string& relation_name,
                                 const std::string& default_database) {
    return default_database + "." + relation_name;
  }

  QueryCache<int64_t, VALUE> by_oid_;
  QueryCache<std::string, VALUE> by_name_;
};

class CatalogDisplayQueryState final : public duckdb::ClientContextState {
public:
  void QueryBegin([[maybe_unused]] duckdb::ClientContext& context) override {
    measurements.Clear();
    total_bytes.Clear();
    database_bytes.Clear();
    fragments_json.Clear();
    statistics.Clear();
    relations.Clear();
    dropped_columns.Clear();
    roles.Clear();
    role_members.Clear();
    object_privileges.Clear();
    table_oids.Clear();
    indexed_table_ids.Clear();
  }

  DatasetMeasurement Measure(duckdb::ClientContext& context, CatalogDisplaySource& source,
                             int64_t relation_oid) {
    return measurements.ByOid(relation_oid,
                              [&] { return source.MeasureRelation(context, relation_oid); });
  }

  DatasetMeasurement Measure(duckdb::ClientContext& context, CatalogDisplaySource& source,
                             const std::string& relation_name,
                             const std::string& default_database) {
    return measurements.ByName(relation_name, default_database, [&] {
      return source.MeasureRelation(context, relation_name, default_database);
    });
  }

  int64_t TotalBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                     int64_t relation_oid) {
    return total_bytes.ByOid(relation_oid,
                             [&] { return source.MeasureTotalBytes(context, relation_oid); });
  }

  int64_t TotalBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                     const std::string& relation_name, const std::string& default_database) {
    return total_bytes.ByName(relation_name, default_database, [&] {
      return source.MeasureTotalBytes(context, relation_name, default_database);
    });
  }

  int64_t DatabaseBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                        const std::string& database_name) {
    return database_bytes.Get(database_name,
                              [&] { return source.MeasureDatabaseBytes(context, database_name); });
  }

  std::string FragmentsJson(duckdb::ClientContext& context, CatalogDisplaySource& source,
                            int64_t relation_oid) {
    return fragments_json.ByOid(relation_oid,
                                [&] { return source.FragmentsJson(context, relation_oid); });
  }

  std::string FragmentsJson(duckdb::ClientContext& context, CatalogDisplaySource& source,
                            const std::string& relation_name, const std::string& default_database) {
    return fragments_json.ByName(relation_name, default_database, [&] {
      return source.FragmentsJson(context, relation_name, default_database);
    });
  }

  const std::vector<RelationDisplay>& Relations(duckdb::ClientContext& context,
                                                CatalogDisplaySource& source) {
    return relations.LoadedOnce([&] { return source.ListRelations(context); });
  }

  const std::vector<TableOidDisplay>& TableOids(duckdb::ClientContext& context,
                                                CatalogDisplaySource& source) {
    return table_oids.LoadedOnce([&] { return source.ListTableOids(context); });
  }

  const std::vector<int64_t>& IndexedTableIds(duckdb::ClientContext& context,
                                              CatalogDisplaySource& source) {
    return indexed_table_ids.LoadedOnce([&] { return source.ListIndexedTableIds(context); });
  }

  const std::vector<TableColumnDisplay>& DroppedColumns(duckdb::ClientContext& context,
                                                        CatalogDisplaySource& source) {
    return dropped_columns.LoadedOnce([&] { return source.ListDroppedTableColumns(context); });
  }

  const std::vector<ColumnStatisticDisplay>& Statistics(duckdb::ClientContext& context,
                                                        CatalogDisplaySource& source) {
    return statistics.LoadedOnce([&] { return source.ListColumnStatistics(context); });
  }

  const std::vector<RoleDisplay>& Roles(duckdb::ClientContext& context,
                                        CatalogDisplaySource& source) {
    return roles.LoadedOnce([&] { return source.ListRoles(context); });
  }

  const std::vector<RoleMemberDisplay>& RoleMembers(duckdb::ClientContext& context,
                                                    CatalogDisplaySource& source) {
    return role_members.LoadedOnce([&] { return source.ListRoleMembers(context); });
  }

  std::vector<PrivilegeDisplay> ObjectPrivileges(duckdb::ClientContext& context,
                                                 CatalogDisplaySource& source,
                                                 const std::string& object_type,
                                                 int64_t object_id) {
    const std::string key = object_type + ":" + std::to_string(object_id);
    return object_privileges.Get(
        key, [&] { return source.ListObjectPrivileges(context, object_type, object_id); });
  }

private:
  RelationCache<DatasetMeasurement> measurements;
  RelationCache<int64_t> total_bytes;
  QueryCache<std::string, int64_t> database_bytes;
  RelationCache<std::string> fragments_json;
  LoadedOnceCache<std::vector<ColumnStatisticDisplay>> statistics;
  LoadedOnceCache<std::vector<RelationDisplay>> relations;
  LoadedOnceCache<std::vector<TableColumnDisplay>> dropped_columns;
  LoadedOnceCache<std::vector<RoleDisplay>> roles;
  LoadedOnceCache<std::vector<RoleMemberDisplay>> role_members;
  QueryCache<std::string, std::vector<PrivilegeDisplay>> object_privileges;
  LoadedOnceCache<std::vector<TableOidDisplay>> table_oids;
  LoadedOnceCache<std::vector<int64_t>> indexed_table_ids;
};

inline CatalogDisplayQueryState& QueryState(duckdb::ClientContext& context) {
  return *context.registered_state->GetOrCreate<CatalogDisplayQueryState>(
      "hyleon_catalog_display_state");
}

template <class ENTRY>
using DisplayListAccess = const std::vector<ENTRY>& (
    CatalogDisplayQueryState::*)(duckdb::ClientContext&, CatalogDisplaySource&);

template <class ENTRY>
int64_t LoadedRowCount(duckdb::ClientContext& context, DisplayListAccess<ENTRY> access) {
  const auto source = GetCatalogDisplaySource();
  if (!source) {
    return 0;
  }
  return static_cast<int64_t>((QueryState(context).*access)(context, *source).size());
}

template <class ENTRY>
const ENTRY* FindLoadedRow(duckdb::ClientContext& context, int64_t index,
                           DisplayListAccess<ENTRY> access) {
  const auto source = GetCatalogDisplaySource();
  if (!source) {
    return nullptr;
  }
  const auto& entries = (QueryState(context).*access)(context, *source);
  if (index < 0 || static_cast<size_t>(index) >= entries.size()) {
    return nullptr;
  }
  return &entries[static_cast<size_t>(index)];
}

template <class ENTRY>
duckdb::ScalarFunction MakeLoadedRowCountFunction(const char* name,
                                                  DisplayListAccess<ENTRY> access) {
  return {
      duckdb::Identifier(name),
      {},
      duckdb::LogicalType::BIGINT,
      [access](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        (void)args;
        result.SetValue(0, duckdb::Value::BIGINT(LoadedRowCount(state.GetContext(), access)));
      }};
}

inline void CreateDisplayScalar(duckdb::CatalogTransaction transaction,
                                [[maybe_unused]] duckdb::SchemaCatalogEntry& schema,
                                const std::string& name, duckdb::ScalarFunction function) {
  function.SetVolatile();
  if (!transaction.db) {
    throw duckdb::InternalException("display helper registration needs a database instance");
  }
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  ::hyleon::common::detail::RegisterHelperFunction(*transaction.db, info, name);
}

inline void CreateDisplayTableFunction(duckdb::CatalogTransaction transaction,
                                       [[maybe_unused]] duckdb::SchemaCatalogEntry& schema,
                                       const std::string& name, duckdb::TableFunction function) {
  if (!transaction.db) {
    throw duckdb::InternalException("display helper registration needs a database instance");
  }
  duckdb::CreateTableFunctionInfo info(std::move(function));
  ::hyleon::common::detail::RegisterHelperFunction(*transaction.db, info, name);
}

inline void SetNull(duckdb::Vector& result, duckdb::idx_t row, const duckdb::LogicalType& type) {
  result.SetValue(row, duckdb::Value(type));
}

template <class WRITE>
void ForEachRow(duckdb::DataChunk& args, WRITE write) {
  for (duckdb::idx_t row = 0; row < args.size(); row++) {
    write(row);
  }
}

inline void SetText(duckdb::Vector& result, duckdb::idx_t row, const std::string& value) {
  if (value.empty()) {
    SetNull(result, row, duckdb::LogicalType::VARCHAR);
  } else {
    result.SetValue(row, duckdb::Value(value));
  }
}

template <class ENTRY, class LOOKUP>
duckdb::ScalarFunction MakeFieldAccessorFunction(const char* name, DisplayListAccess<ENTRY> access,
                                                 const duckdb::LogicalType& type, LOOKUP lookup) {
  return duckdb::ScalarFunction(
      duckdb::Identifier(name), {duckdb::LogicalType::BIGINT, duckdb::LogicalType::VARCHAR}, type,
      [access, type, lookup](duckdb::DataChunk& args, duckdb::ExpressionState& state,
                             duckdb::Vector& result) {
        auto& context = state.GetContext();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto index = args.GetValue(0, row);
          const auto field = args.GetValue(1, row);
          const ENTRY* const entry =
              (index.IsNull() || field.IsNull())
                  ? nullptr
                  : FindLoadedRow(context, index.GetValue<int64_t>(), access);
          std::optional<duckdb::Value> value;
          if (entry != nullptr) {
            value = lookup(*entry, field.GetValue<std::string>());
          }
          result.SetValue(row, value.value_or(duckdb::Value(type)));
        });
      });
}

template <class COMPUTE>
duckdb::ScalarFunction MakeArgumentScalarFunction(const char* name,
                                                  std::vector<duckdb::LogicalType> arguments,
                                                  const duckdb::LogicalType& return_type,
                                                  duckdb::resolve_scalar_types_t resolve_types,
                                                  COMPUTE compute) {
  duckdb::ScalarFunction function(
      duckdb::Identifier(name), std::move(arguments), return_type,
      [compute = std::move(compute), return_type](
          duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto argument = args.GetValue(0, row);
          if (argument.IsNull() || !source) {
            SetNull(result, row, return_type);
            return;
          }
          const auto default_database =
              args.ColumnCount() > 1 ? ReadDefaultDatabase(args, row) : std::string();
          const auto value = compute(context, *source, argument, default_database);
          if (value.has_value()) {
            result.SetValue(row, *value);
          } else {
            SetNull(result, row, return_type);
          }
        });
      });
  function.SetResolveTypesCallback(resolve_types);
  return function;
}

enum class PrivilegeObjectKind : unsigned char { Table, Schema, Database };

std::string RelationRegistrySelect();
std::string IndexSourceSelect(duckdb::Connection& connection);
std::string IndexRegistrySelect(const std::string& index_select);
std::string DroppedColumnsSelect();
std::string PgRelationsSelect();
std::string PgDatabaseSelect();
std::string PgNamespaceSelect();
std::optional<duckdb::Value> TableOidValue(duckdb::ClientContext& context,
                                           const std::string& catalog, const std::string& schema,
                                           const std::string& table);
duckdb::ScalarFunction MakeRelationMetricFunction(const char* name, RelationMetric metric);
duckdb::ScalarFunction MakeRelationRowsFunction(const char* name, bool fragments);
duckdb::ScalarFunction MakeRelationVersionFunction();
duckdb::ScalarFunction MakeRelationFragmentsJsonFunction();
duckdb::ScalarFunction MakeDatabaseSizeFunction();
duckdb::ScalarFunction MakeCreateTableFunction();
duckdb::ScalarFunction MakeTableOidFunction();
duckdb::ScalarFunction MakeTableHasIndexFunction();
duckdb::ScalarFunction MakeRelationHasIndexFunction();
duckdb::ScalarFunction MakeAclAccessorFunction(const char* name,
                                               DisplayListAccess<RelationDisplay> access);
duckdb::ScalarFunction MakePrivilegeFunction(const char* name, PrivilegeObjectKind kind);
duckdb::TableFunction MakeRoleListTableFunction();
duckdb::TableFunction MakeRoleMemberListTableFunction();
duckdb::ScalarFunction MakeStatisticsTextFunction();
duckdb::ScalarFunction MakeStatisticsDoubleFunction();
duckdb::ScalarFunction MakeRegistryTextFunction();
duckdb::ScalarFunction MakeRegistryBigintFunction();
duckdb::ScalarFunction MakeRoleTextFunction();
duckdb::ScalarFunction MakeRoleBigintFunction();
duckdb::ScalarFunction MakeRoleMemberBigintFunction();
duckdb::ScalarFunction MakeDroppedColumnTextFunction();
duckdb::ScalarFunction MakeDroppedColumnBigintFunction();

}

}
