#include "lance_loader.hpp"
#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "hyleon/extension/session_option.hpp"
#include "hyleon/storage/dataset/json_arrow.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/sql/analyze.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/storage/sql/secrets.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "lance_grammar.hpp"
using namespace ::duckdb;
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::extension {}
using namespace hyleon::extension;
using namespace hyleon::storage;

namespace hyleon::sql {
void RegisterLanceScan(ExtensionLoader& loader);
void RegisterLanceScanOptimizer(DBConfig& config);
}
namespace hyleon::storage {
void RegisterLanceSearch(ExtensionLoader& loader);
void RegisterLanceIndex(DBConfig& config, ExtensionLoader& loader);
}
namespace hyleon::storage {
void RegisterLanceWrite(ExtensionLoader& loader);
}
namespace hyleon::storage {
void RegisterLanceMaintenance(ExtensionLoader& loader);
void InitializeLanceMaintenancePlan();
}
namespace hyleon::storage {
void RegisterLanceReplacement(DBConfig& config);
}
namespace hyleon::storage {
void InitializeHyleonCatalogPlan();
}

namespace hyleon::extension {

void RegisterLanceStorage(DBConfig& config);

namespace {

void RegisterInternal(ExtensionLoader& loader) {
  ::hyleon::sql::RegisterLanceScan(loader);
  ::hyleon::storage::RegisterLanceSearch(loader);
  ::hyleon::storage::RegisterLanceWrite(loader);
  ::hyleon::storage::RegisterLanceMaintenance(loader);
}

}

void RegisterLance(ExtensionLoader& loader) {
  RegisterInternal(loader);

  auto& instance = loader.GetDatabaseInstance();
  RegisterLanceSecrets(instance);
  auto& config = DBConfig::GetConfig(instance);
  hyleon::extension::RegisterSessionOptions(config, LANCE_OPTIONS());
  hyleon::extension::RegisterSessionOptions(config, CACHE_OPTIONS());
  RegisterLanceJsonArrow(config);
  ::hyleon::sql::RegisterLanceScanOptimizer(config);
  RegisterMetadataOptions(config);
  RegisterLanceStorage(config);
  ::hyleon::storage::RegisterLanceReplacement(config);
  ::hyleon::storage::RegisterLanceIndex(config, loader);
  ::hyleon::storage::InitializeLanceMaintenancePlan();
  ::hyleon::storage::InitializeHyleonCatalogPlan();
  InitializeHyleonAnalyzePlan();
  RegisterLanceGrammar(instance);
}

}
