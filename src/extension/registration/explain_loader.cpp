#include "explain_loader.hpp"

#include "duckdb/hyleon/operators/explain/explain_tree_renderer.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/profiler_extension.hpp"
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;

namespace duckdb::hyleon::extension::registration {

namespace {

constexpr const char* kExplicitTreeFormat = "tree";
constexpr const char* kTreeWithoutTimingFormat = "tree_notiming";
constexpr const char* kDefaultExplainFormat = "default";
constexpr const char* kDefaultProfilerFormat = "query_tree";

}

void RegisterExplain(ExtensionLoader& loader) {
  auto& db = loader.GetDatabaseInstance();
  auto profiler_extension = make_shared_ptr<ProfilerExtension>();
  profiler_extension->create_renderer = [](ClientContext& context) -> unique_ptr<TreeRenderer> {
    auto renderer = make_uniq<ExplainTreeRenderer>();
    renderer->Configure(ClientConfig::GetConfig(context).profiling_renderer_settings);
    return renderer;
  };

  auto without_timing = make_shared_ptr<ProfilerExtension>();
  without_timing->create_renderer = [](ClientContext& context) -> unique_ptr<TreeRenderer> {
    auto renderer = make_uniq<ExplainTreeRenderer>();
    renderer->Configure(ClientConfig::GetConfig(context).profiling_renderer_settings);
    renderer->SetTiming(false);
    return renderer;
  };

  ProfilerExtension::Register(db.config, kExplicitTreeFormat, profiler_extension);
  ProfilerExtension::Register(db.config, kTreeWithoutTimingFormat, without_timing);
  ProfilerExtension::Register(db.config, kDefaultExplainFormat, profiler_extension);
  ProfilerExtension::Register(db.config, kDefaultProfilerFormat, profiler_extension);
}

}
