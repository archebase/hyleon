#include "duckdb/hyleon/storage/lance/lance_common.hpp"

namespace duckdb::hyleon::storage::lance {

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
