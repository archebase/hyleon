#pragma once

#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/failure/errors.hpp"

namespace hyleon::sql {

using duckdb::Connection;
using duckdb::InvalidInputException;
using duckdb::QueryResult;
using duckdb::unique_ptr;

inline unique_ptr<QueryResult> QueryOrThrow(Connection& connection, const std::string& sql,
                                            const std::string& description) {
  auto result = connection.Query(sql);
  if (::hyleon::common::Failed(result.get())) {
    throw InvalidInputException("%s: %s", description,
                                ::hyleon::common::DescribeFailure(result.get()).message);
  }
  return result;
}

}
