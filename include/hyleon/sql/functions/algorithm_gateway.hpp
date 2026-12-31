#pragma once

#include "duckdb.hpp"
#include "hyleon/sql/functions/algorithm_framing.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;

AlgorithmMessage RunAlgorithmBatch(ClientContext& context, const string& job,
                                   const AlgorithmMessage& request);

}
