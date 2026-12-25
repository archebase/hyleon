#include "export_loader.hpp"

namespace duckdb {

void LoadExport(ExtensionLoader& loader) {
  physical_ai::LoadLerobotCopy(loader);
  physical_ai::LoadZarrCopy(loader);
}

}
