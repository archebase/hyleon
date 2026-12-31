#pragma once

#include <string>
#include <vector>

#include "catch.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/testing/test_helpers.hpp"

namespace hyleon::testing {

struct NullGuardCase {
  std::string call;
};

inline void RequireNullRows(duckdb::Connection& session, const std::vector<NullGuardCase>& cases) {
  for (const auto& function : cases) {
    INFO("call: " << function.call);
    const auto rows = QueryRowsAsText(session, "SELECT (" + function.call + ") IS NULL");
    REQUIRE((rows.size() == 1));
    REQUIRE((rows.at(0) == "true"));
    const auto computed =
        QueryRowsAsText(session, "SELECT (" + function.call + " IS NOT NULL)::INTEGER");
    REQUIRE((computed.size() == 1));
    REQUIRE((computed.at(0) == "0"));
  }
}

}
