#include "catch.hpp"

#include "duckdb/common/exception.hpp"
#include "hyleon/storage/maintenance/maintenance_op.hpp"

#include <cstdint>
#include <cstring>
#include <string>
namespace hyleon::storage {}
using namespace hyleon::storage;
using namespace hyleon::storage;

namespace {

using duckdb::InternalException;
using duckdb::string;
using ::hyleon::storage::LanceMaintenanceOp;
using ::hyleon::storage::LanceMaintenanceOpSpec;

LanceMaintenanceOp UnknownLanceMaintenanceOp() {
  const uint8_t raw = 99;
  auto value = LanceMaintenanceOp::OPTIMIZE;
  std::memcpy(&value, &raw, sizeof(value));
  return value;
}

}

TEST_CASE("A maintenance op resolves to its statement and metric name", "[lance_maintenance_op]") {
  const LanceMaintenanceOpSpec& optimize = LanceMaintenanceOpSpecFor(LanceMaintenanceOp::OPTIMIZE);
  REQUIRE((optimize.op == LanceMaintenanceOp::OPTIMIZE));
  REQUIRE((string(optimize.statement_name) == "OPTIMIZE"));
  REQUIRE((string(optimize.metric_name) == "optimize"));
  const LanceMaintenanceOpSpec& vacuum = LanceMaintenanceOpSpecFor(LanceMaintenanceOp::VACUUM);
  REQUIRE((vacuum.op == LanceMaintenanceOp::VACUUM));
  REQUIRE((string(vacuum.statement_name) == "VACUUM"));
  REQUIRE((string(vacuum.metric_name) == "vacuum"));
  REQUIRE((string(LanceMaintenanceStatementName(LanceMaintenanceOp::OPTIMIZE)) == "OPTIMIZE"));
  REQUIRE((string(LanceMaintenanceMetricName(LanceMaintenanceOp::VACUUM)) == "vacuum"));
}

TEST_CASE("A maintenance op outside the enumeration refuses to resolve", "[lance_maintenance_op]") {
  const auto unknown = UnknownLanceMaintenanceOp();
  REQUIRE_THROWS_AS(LanceMaintenanceOpSpecFor(unknown), InternalException);
  try {
    LanceMaintenanceOpSpecFor(unknown);
    FAIL("an unknown maintenance op has to throw");
  } catch (const InternalException& error) {
    REQUIRE((string(error.what()).find("unknown maintenance op") != string::npos));
  }
}
