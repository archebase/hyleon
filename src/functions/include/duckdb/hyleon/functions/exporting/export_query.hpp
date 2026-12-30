#pragma once

#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/failure/errors.hpp"
using namespace ::hyleon::common::failure;

namespace duckdb::hyleon::functions::exporting {

inline unique_ptr<QueryResult> QueryOrThrow(Connection& connection, const std::string& sql,
                                            const std::string& description) {
  auto result = connection.Query(sql);
  if (::hyleon::common::failure::Failed(result.get())) {
    throw InvalidInputException("%s: %s", description,
                                ::hyleon::common::failure::DescribeFailure(result.get()).message);
  }
  return result;
}

}
