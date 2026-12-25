#pragma once

#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "pgwire/errors.hpp"

namespace duckdb::physical_ai {

inline unique_ptr<QueryResult> QueryOrThrow(Connection& connection, const std::string& sql,
                                            const std::string& description) {
  auto result = connection.Query(sql);
  if (hyleon::pgwire::Failed(result.get())) {
    throw InvalidInputException("%s: %s", description,
                                hyleon::pgwire::DescribeFailure(result.get()).message);
  }
  return result;
}

}
