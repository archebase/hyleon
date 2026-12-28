#pragma once

namespace duckdb {
class DuckDB;
}

namespace hyleon::maintenance {

class MaintenanceController;

void RegisterMaintenanceParserExtension(duckdb::DuckDB& database, MaintenanceController& controller);

}
