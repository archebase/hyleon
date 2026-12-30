#include "export_loader.hpp"
#include "duckdb/hyleon/functions/exporting/export_registration.hpp"

namespace duckdb::hyleon::extension::registration {

void RegisterExport(ExtensionLoader& loader) {
  duckdb::hyleon::functions::exporting::RegisterLerobotCopy(loader);
  duckdb::hyleon::functions::exporting::RegisterZarrCopy(loader);
}

}
