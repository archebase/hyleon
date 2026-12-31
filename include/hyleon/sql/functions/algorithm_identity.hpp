#pragma once

#include "duckdb.hpp"
namespace duckdb {
class ExtensionLoader;
}

namespace hyleon::sql {
using namespace ::duckdb;

string JobFingerprint(const string& version, const string& algo_args);

void RegisterJobFingerprintFunction(ExtensionLoader& loader);

}
