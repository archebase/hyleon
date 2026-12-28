#include <string>
#define DUCKDB_EXTENSION_MAIN

#include "physical_ai_extension.hpp"

#include "ai_loader.hpp"
#include "algorithm_loader.hpp"
#include "auth/auth_functions.hpp"
#include "auth/role_statements.hpp"
#include "blob_loader.hpp"
#include "depth_loader.hpp"
#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "explain_loader.hpp"
#include "export_loader.hpp"
#include "function_library/function_statements.hpp"
#include "image_loader.hpp"
#include "lance_loader.hpp"
#include "mcap_copy.hpp"
#include "mcap_functions.hpp"
#include "mp4_copy.hpp"
#include "perception_loader.hpp"
#include "quality_loader.hpp"
#include "stereo_loader.hpp"
#include "video_loader.hpp"

namespace duckdb {

void PhysicalAiExtension::Load(ExtensionLoader& loader) {
  LoadLance(loader);
  RegisterHyleonRoleStatements(loader);
  ::hyleon::auth::RegisterAuthFunctions(loader);
  ::hyleon::auth::RegisterAuthPlannerExtension(loader.GetDatabaseInstance());
  RegisterHyleonFunctionOptions(loader.GetDatabaseInstance());
  RegisterHyleonFunctionStatements(loader);
  LoadBlob(loader);
  LoadAI(loader);
  LoadAlgorithm(loader);
  LoadVideo(loader);
  LoadImage(loader);
  LoadDepth(loader);
  LoadMcap(loader);
  LoadMcapFunctions(loader);
  LoadMp4Copy(loader);
  LoadExport(loader);
  LoadPerception(loader);
  LoadQuality(loader);
  LoadStereo(loader);
  LoadExplain(loader);
}

std::string PhysicalAiExtension::Name() {
  return "physical_ai";
}

std::string PhysicalAiExtension::Version() const {
#ifdef EXT_VERSION_PHYSICAL_AI
  return EXT_VERSION_PHYSICAL_AI;
#else
  return "";
#endif
}

}

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(physical_ai, loader) {
  duckdb::PhysicalAiExtension extension;
  extension.Load(loader);
}

DUCKDB_EXTENSION_API void physical_ai_init(duckdb::DatabaseInstance& db) {
  duckdb::DuckDB db_wrapper(db);
  db_wrapper.LoadStaticExtension<duckdb::PhysicalAiExtension>();
}

DUCKDB_EXTENSION_API const char* physical_ai_version() {
  return duckdb::DuckDB::LibraryVersion();
}
}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
