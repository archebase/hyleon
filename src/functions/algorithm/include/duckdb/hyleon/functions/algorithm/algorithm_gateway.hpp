#pragma once

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"

namespace duckdb::hyleon::functions::algorithm {

AlgorithmMessage RunAlgorithmBatch(ClientContext& context, const string& job,
                                   const AlgorithmMessage& request);

}
