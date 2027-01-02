#pragma once

namespace hyleon::sql {

// Registers the framework ExchangeWriter / ExchangeReader DAG operators.
void RegisterExchangeOperators();
void RegisterExchangeReaderOperator();

}  // namespace hyleon::sql
