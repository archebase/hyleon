#pragma once

#include "duckdb/common/exception.hpp"

#include <array>
#include <cstdint>

namespace hyleon::storage {

using duckdb::InternalException;

enum class LanceMaintenanceOp : uint8_t {
  OPTIMIZE = 1,
  VACUUM = 2,
};

struct LanceMaintenanceOpSpec {
  LanceMaintenanceOp op;
  const char* statement_name;
  const char* metric_name;
};

inline const LanceMaintenanceOpSpec& LanceMaintenanceOpSpecFor(LanceMaintenanceOp op) {
  static constexpr std::array<LanceMaintenanceOpSpec, 2> specs = {{
      {LanceMaintenanceOp::OPTIMIZE, "OPTIMIZE", "optimize"},
      {LanceMaintenanceOp::VACUUM, "VACUUM", "vacuum"},
  }};
  for (const auto& spec : specs) {
    if (spec.op == op) {
      return spec;
    }
  }
  throw InternalException("unknown maintenance op");
}

inline const char* LanceMaintenanceStatementName(LanceMaintenanceOp op) {
  return LanceMaintenanceOpSpecFor(op).statement_name;
}

inline const char* LanceMaintenanceMetricName(LanceMaintenanceOp op) {
  return LanceMaintenanceOpSpecFor(op).metric_name;
}

}
