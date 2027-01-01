#pragma once

namespace hyleon::storage {

// Registers the Add Index scenario's operator handlers in the generic DAG
// task registry. The framework scheduler and worker do not know about index
// operators; they dispatch by operator name.
void RegisterServerlessIndexTaskHandlers();

}  // namespace hyleon::storage
