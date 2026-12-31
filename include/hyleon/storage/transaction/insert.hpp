#pragma once

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/execution/physical_operator.hpp"

namespace hyleon::storage {

using duckdb::Catalog;
using duckdb::ClientContext;
using duckdb::LogicalInsert;
using duckdb::optional_ptr;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlanGenerator;
using duckdb::vector;
using std::string;

class LanceTableEntry;
}
namespace hyleon::metadata {
class MetadataStore;
}
namespace duckdb {
class LogicalInsert;
class PhysicalPlanGenerator;
}

namespace hyleon::storage {

PhysicalOperator& PlanLanceInsertAppend(ClientContext& context, PhysicalPlanGenerator& planner,
                                        LogicalInsert& op, optional_ptr<PhysicalOperator> plan);

void RegisterLancePendingAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                ::hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path);

struct LanceFinishOutcome {
  void* transaction = nullptr;
  string error;

  [[nodiscard]] bool Pending() const {
    return error.empty() && transaction != nullptr;
  }
};

LanceFinishOutcome FinishLanceAppend(int32_t rc, void* transaction, const string& dataset_uri,
                                     const string& statement, const string& error_context);

void CommitOrRegisterLanceAppend(ClientContext& context, const LanceTableEntry& table,
                                 string dataset_uri, vector<string> option_keys,
                                 vector<string> option_values, const LanceFinishOutcome& outcome,
                                 const string& write_mode);
}
