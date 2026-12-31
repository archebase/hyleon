#pragma once

#include "duckdb.hpp"
#include "hyleon/sql/functions/algorithm_framing.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

AlgorithmMessage RunAlgorithmBatch(ClientContext& context, const string& job,
                                   const AlgorithmMessage& request);

}
