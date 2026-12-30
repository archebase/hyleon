#include <string>
#define DUCKDB_EXTENSION_MAIN

#include "duckdb/hyleon_extension.hpp"

#include "duckdb.hpp"
#include "duckdb/hyleon/auth/auth_functions.hpp"
#include "duckdb/hyleon/auth/role_statements.hpp"
#include "duckdb/hyleon/functions/exporting/export_registration.hpp"
#include "duckdb/hyleon/functions/library/function_statements.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_copy.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_functions.hpp"
#include "duckdb/hyleon/functions/video/mp4_copy.hpp"
#include "duckdb/hyleon/storage/lance/catalog/display.hpp"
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
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::extension::registration {}
using namespace duckdb::hyleon::extension::registration;
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::functions::video {}
using namespace duckdb::hyleon::functions::video;

namespace duckdb {

void HyleonExtension::Load(ExtensionLoader& loader) {
  duckdb::hyleon::extension::registration::RegisterLance(loader);
  RegisterHyleonRoleStatements(loader);
  ::duckdb::hyleon::auth::RegisterAuthFunctions(loader);
  ::duckdb::hyleon::auth::RegisterAuthPlannerExtension(loader.GetDatabaseInstance());
  RegisterHyleonFunctionOptions(loader.GetDatabaseInstance());
  RegisterHyleonFunctionStatements(loader);
  duckdb::hyleon::extension::registration::RegisterBlob(loader);
  duckdb::hyleon::extension::registration::RegisterAI(loader);
  duckdb::hyleon::extension::registration::RegisterAlgorithm(loader);
  duckdb::hyleon::extension::registration::RegisterVideo(loader);
  duckdb::hyleon::extension::registration::RegisterImage(loader);
  duckdb::hyleon::extension::registration::RegisterDepth(loader);
  duckdb::hyleon::functions::mcap::RegisterMcapCopy(loader);
  duckdb::hyleon::functions::mcap::RegisterMcapFunctions(loader);
  duckdb::hyleon::functions::video::RegisterMp4Copy(loader);
  duckdb::hyleon::extension::registration::RegisterExport(loader);
  duckdb::hyleon::extension::registration::RegisterPerception(loader);
  duckdb::hyleon::extension::registration::RegisterQuality(loader);
  duckdb::hyleon::extension::registration::RegisterStereo(loader);
  duckdb::hyleon::extension::registration::RegisterExplain(loader);
  ::hyleon::pgwire::SetCatalogDisplaySource(
      duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource());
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
