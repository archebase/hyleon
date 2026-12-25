#include "lance_loader.hpp"
#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "lance_analyze.hpp"
#include "lance_common.hpp"
#include "lance_grammar.hpp"
#include "lance_json_arrow.hpp"
#include "lance_metadata_store.hpp"
#include "lance_secrets.hpp"
#include "session_option.hpp"

namespace duckdb {

void RegisterLanceMaintenance(ExtensionLoader& loader);
void InitializeLanceMaintenancePlan();
void RegisterHyleonCatalogStatements(ExtensionLoader& loader);
void InitializeHyleonCatalogPlan();
void RegisterLanceScan(ExtensionLoader& loader);
void RegisterLanceSearch(ExtensionLoader& loader);
void RegisterLanceReplacement(DBConfig& config);
void RegisterLanceWrite(ExtensionLoader& loader);
void RegisterLanceStorage(DBConfig& config);
void RegisterLanceIndex(DBConfig& config, ExtensionLoader& loader);
void RegisterLanceIndexIncremental(ExtensionLoader& loader);
void RegisterLanceScanOptimizer(DBConfig& config);

namespace {

void LoadInternal(ExtensionLoader& loader) {
  RegisterLanceScan(loader);
  RegisterLanceSearch(loader);
  RegisterLanceWrite(loader);
  RegisterLanceMaintenance(loader);
  RegisterHyleonCatalogStatements(loader);
  RegisterHyleonAnalyzeStatements(loader);
}

}

void LoadLance(ExtensionLoader& loader) {
  LoadInternal(loader);

  auto& instance = loader.GetDatabaseInstance();
  RegisterLanceSecrets(instance);
  auto& config = DBConfig::GetConfig(instance);
  physical_ai::RegisterSessionOptions(config, LANCE_OPTIONS());
  physical_ai::RegisterSessionOptions(config, CACHE_OPTIONS());
  RegisterLanceJsonArrow(config);
  RegisterLanceScanOptimizer(config);
  RegisterMetadataOptions(config);
  RegisterLanceStorage(config);
  RegisterLanceReplacement(config);
  RegisterLanceIndex(config, loader);
  RegisterLanceIndexIncremental(loader);
  InitializeLanceMaintenancePlan();
  InitializeHyleonCatalogPlan();
  InitializeHyleonAnalyzePlan();
  RegisterLanceGrammar(instance);
}

}
