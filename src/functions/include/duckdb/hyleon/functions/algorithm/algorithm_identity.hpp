#pragma once

#include "duckdb.hpp"
namespace duckdb {
class ExtensionLoader;
}

namespace duckdb::hyleon::functions::algorithm {

string JobFingerprint(const string& version, const string& algo_args);

void RegisterJobFingerprintFunction(ExtensionLoader& loader);

}
