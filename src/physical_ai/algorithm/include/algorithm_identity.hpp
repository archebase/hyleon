#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace physical_ai {

string JobFingerprint(const string& version, const string& algo_args);

void RegisterJobFingerprintFunction(ExtensionLoader& loader);

}
}
