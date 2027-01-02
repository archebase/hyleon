#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"

#include "hyleon/extension/session_option.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/arrow_compat.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"

#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::extension;

#include "hyleon/sql/operators/lance_insert.hpp"

namespace hyleon::storage {

namespace {

bool StrictUniqueEnabled(ClientContext& context) {
  return hyleon::extension::ReadOptionFlag(context, LANCE_OPTIONS(), kLanceStrictUniqueSetting);
}

string UniqueConstraintKeyColumns(const TableCatalogEntry& table, const UniqueConstraint& unique) {
  vector<string> names;
  for (auto index : unique.GetLogicalIndexes(table.GetColumns())) {
    names.push_back(table.GetColumns().GetColumn(index).Name().GetIdentifierName());
  }
  return StringUtil::Join(names, ", ");
}

void RefuseUncheckedAppend(ClientContext& context, const TableCatalogEntry& table) {
  if (!StrictUniqueEnabled(context)) {
    return;
  }
  for (const auto& constraint : table.GetConstraints()) {
    if (constraint->type != ConstraintType::UNIQUE) {
      continue;
    }
    auto& unique = constraint->Cast<UniqueConstraint>();
    const string key_columns = UniqueConstraintKeyColumns(table, unique);
    throw NotImplementedException(
        "INSERT into Lance table '%s' is refused while %s is on: the table "
        "declares %s (%s), which "
        "an append cannot check; state the conflict handling with ON CONFLICT "
        "(%s) DO UPDATE or DO "
        "NOTHING, or SET %s = false",
        table.name.GetIdentifierName(), kLanceStrictUniqueSetting,
        unique.IsPrimaryKey() ? "PRIMARY KEY" : "UNIQUE", key_columns, key_columns,
        kLanceStrictUniqueSetting);
  }
}

}  // namespace

PhysicalOperator& PlanLanceInsertAppend(ClientContext& context, PhysicalPlanGenerator& planner,
                                        LogicalInsert& op, optional_ptr<PhysicalOperator> plan) {
  if (op.return_chunk) {
    throw NotImplementedException("Lance INSERT does not support RETURNING yet");
  }
  if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
    throw NotImplementedException("Lance INSERT does not support ON CONFLICT");
  }
  if (!plan) {
    throw InternalException("Lance INSERT requires a child plan");
  }

  if (!op.column_index_map.empty()) {
    plan = planner.ResolveDefaultsProjection(op, *plan);
  }

  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceInsertAppend");
  RefuseCoercedColumnWrite(*lance_table, "INSERT into");
  RefuseUncheckedAppend(context, *lance_table);

  vector<string> column_names;
  vector<LogicalType> column_types;
  for (const auto& col : op.table.GetColumns().Physical()) {
    column_names.push_back(col.Name().GetIdentifierName());
    column_types.push_back(col.Type());
  }

  auto& insert =
      planner.Make<PhysicalLanceInsert>(op.types, *lance_table, std::move(column_names),
                                        std::move(column_types), op.estimated_cardinality);
  insert.children.push_back(*plan);
  return insert;
}

}  // namespace hyleon::storage
