#pragma once

#include "algorithm_framing.hpp"
#include "duckdb.hpp"

namespace duckdb::physical_ai {

AlgorithmMessage RunAlgorithmBatch(ClientContext& context, const string& job,
                                   const AlgorithmMessage& request);

}
