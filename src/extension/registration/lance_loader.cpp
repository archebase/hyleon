#include "lance_loader.hpp"
#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/dataset/json_arrow.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/analyze.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/secrets.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "lance_grammar.hpp"
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::operators::lance {
void RegisterLanceScan(ExtensionLoader& loader);
void RegisterLanceScanOptimizer(DBConfig& config);
}
namespace duckdb::hyleon::storage::lance::index {
void RegisterLanceSearch(ExtensionLoader& loader);
void RegisterLanceIndex(DBConfig& config, ExtensionLoader& loader);
}
namespace duckdb::hyleon::storage::lance::transaction {
void RegisterLanceWrite(ExtensionLoader& loader);
}
namespace duckdb::hyleon::storage::lance::maintenance {
void RegisterLanceMaintenance(ExtensionLoader& loader);
void InitializeLanceMaintenancePlan();
}
namespace duckdb::hyleon::storage::lance::sql {
void RegisterLanceReplacement(DBConfig& config);
}
namespace duckdb::hyleon::storage::lance::catalog {
void InitializeHyleonCatalogPlan();
}

namespace duckdb::hyleon::extension::registration {

void RegisterLanceStorage(DBConfig& config);

namespace {

void RegisterInternal(ExtensionLoader& loader) {
  ::duckdb::hyleon::operators::lance::RegisterLanceScan(loader);
  ::duckdb::hyleon::storage::lance::index::RegisterLanceSearch(loader);
  ::duckdb::hyleon::storage::lance::transaction::RegisterLanceWrite(loader);
  ::duckdb::hyleon::storage::lance::maintenance::RegisterLanceMaintenance(loader);
}

}

void RegisterLance(ExtensionLoader& loader) {
  RegisterInternal(loader);

  auto& instance = loader.GetDatabaseInstance();
  RegisterLanceSecrets(instance);
  auto& config = DBConfig::GetConfig(instance);
  duckdb::hyleon::extension::RegisterSessionOptions(config, LANCE_OPTIONS());
  duckdb::hyleon::extension::RegisterSessionOptions(config, CACHE_OPTIONS());
  RegisterLanceJsonArrow(config);
  ::duckdb::hyleon::operators::lance::RegisterLanceScanOptimizer(config);
  RegisterMetadataOptions(config);
  RegisterLanceStorage(config);
  ::duckdb::hyleon::storage::lance::sql::RegisterLanceReplacement(config);
  ::duckdb::hyleon::storage::lance::index::RegisterLanceIndex(config, loader);
  ::duckdb::hyleon::storage::lance::maintenance::InitializeLanceMaintenancePlan();
  ::duckdb::hyleon::storage::lance::catalog::InitializeHyleonCatalogPlan();
  InitializeHyleonAnalyzePlan();
  RegisterLanceGrammar(instance);
}

}
