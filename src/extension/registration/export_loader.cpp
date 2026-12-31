#include "export_loader.hpp"
#include "hyleon/sql/functions/export_registration.hpp"

using namespace ::duckdb;

namespace hyleon::extension {

void RegisterExport(ExtensionLoader& loader) {
  hyleon::sql::RegisterLerobotCopy(loader);
  hyleon::sql::RegisterZarrCopy(loader);
}

}
