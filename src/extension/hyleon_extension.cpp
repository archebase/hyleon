#include <string>
#define DUCKDB_EXTENSION_MAIN

#include "duckdb/hyleon_extension.hpp"

#include "duckdb.hpp"
#include "hyleon/auth/auth_functions.hpp"
#include "hyleon/auth/role_statements.hpp"
#include "hyleon/sql/functions/export_registration.hpp"
#include "hyleon/sql/functions/function_statements.hpp"
#include "hyleon/sql/functions/mcap_copy.hpp"
#include "hyleon/sql/functions/mcap_functions.hpp"
#include "hyleon/sql/functions/mp4_copy.hpp"
#include "hyleon/storage/catalog/display.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/pgwire/catalog_display.hpp"
#include "registration/ai_loader.hpp"
#include "registration/algorithm_loader.hpp"
#include "registration/blob_loader.hpp"
#include "registration/depth_loader.hpp"
#include "registration/explain_loader.hpp"
#include "registration/export_loader.hpp"
#include "registration/image_loader.hpp"
#include "registration/lance_loader.hpp"
#include "registration/perception_loader.hpp"
#include "registration/quality_loader.hpp"
#include "registration/stereo_loader.hpp"
#include "registration/video_loader.hpp"
using namespace ::duckdb;
namespace hyleon::auth {}
using namespace hyleon::auth;
namespace hyleon::extension {}
using namespace hyleon::extension;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;

namespace duckdb {

void HyleonExtension::Load(ExtensionLoader& loader) {
  hyleon::extension::RegisterLance(loader);
  RegisterHyleonRoleStatements(loader);
  ::hyleon::auth::RegisterAuthFunctions(loader);
  ::hyleon::auth::RegisterAuthPlannerExtension(loader.GetDatabaseInstance());
  RegisterHyleonFunctionOptions(loader.GetDatabaseInstance());
  RegisterHyleonFunctionStatements(loader);
  hyleon::extension::RegisterBlob(loader);
  hyleon::extension::RegisterAI(loader);
  hyleon::extension::RegisterAlgorithm(loader);
  hyleon::extension::RegisterVideo(loader);
  hyleon::extension::RegisterImage(loader);
  hyleon::extension::RegisterDepth(loader);
  hyleon::sql::RegisterMcapCopy(loader);
  hyleon::sql::RegisterMcapFunctions(loader);
  hyleon::sql::RegisterMp4Copy(loader);
  hyleon::extension::RegisterExport(loader);
  hyleon::extension::RegisterPerception(loader);
  hyleon::extension::RegisterQuality(loader);
  hyleon::extension::RegisterStereo(loader);
  hyleon::extension::RegisterExplain(loader);
  ::hyleon::pgwire::SetCatalogDisplaySource(
      hyleon::storage::CreateMetadataCatalogDisplaySource());
}

std::string HyleonExtension::Name() {
  return "hyleon";
}

std::string HyleonExtension::Version() const {
#ifdef EXT_VERSION_HYLEON
  return EXT_VERSION_HYLEON;
#else
  return "";
#endif
}

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(hyleon, loader) {
  duckdb::HyleonExtension extension;
  extension.Load(loader);
}

DUCKDB_EXTENSION_API void hyleon_init(duckdb::DatabaseInstance& db) {
  duckdb::DuckDB db_wrapper(db);
  db_wrapper.LoadStaticExtension<duckdb::HyleonExtension>();
}

DUCKDB_EXTENSION_API const char* hyleon_version() {
  return duckdb::DuckDB::LibraryVersion();
}
}

}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
