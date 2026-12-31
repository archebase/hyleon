#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"

using namespace ::duckdb;

namespace hyleon::storage {

bool LanceDatasetMemWalEnabled(void* dataset) {
  if (dataset == nullptr) {
    return false;
  }
  char* json = nullptr;
  if (lance_dataset_mem_wal_status(dataset, &json) != 0) {
    LanceFreeFfiString(json);
    throw IOException("Failed to read the MemWAL status of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  if (json == nullptr) {
    throw IOException(
        "Failed to read the MemWAL status of the Lance dataset: "
        "the Lance layer returned no "
        "status");
  }
  const string status = LanceTakeFfiString(json);
  return status.find("\"enabled\":true") != string::npos;
}

}
