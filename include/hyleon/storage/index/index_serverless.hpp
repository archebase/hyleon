#pragma once

namespace hyleon::storage {

// Registers the Add Index scenario operators in the generic DAG operator
// registry. Framework operators (ExchangeWriter / ExchangeReader) are
// registered separately by hyleon::sql::RegisterExchangeOperators().
void RegisterServerlessIndexOperators();

}  // namespace hyleon::storage
