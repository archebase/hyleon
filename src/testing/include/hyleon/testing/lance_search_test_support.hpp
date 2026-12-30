#pragma once

#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "catch.hpp"
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace hyleon::testing {

struct RejectedSearchOption {
  std::string sql;
  std::string message;
};

inline const std::array<RejectedSearchOption, 13>& RejectedSearchOptions() {
  static const std::array<RejectedSearchOption, 13> rejected = [] {
    const std::string dataset = "'" + LanceTestData("search_test_data.lance") + "'";
    const std::string vector_prefix =
        "SELECT * FROM lance_vector_search(" + dataset + ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4]";
    const std::string fts_prefix = "SELECT * FROM lance_fts(" + dataset + ", 'text', 'puppy'";
    const std::string hybrid_prefix = "SELECT * FROM lance_hybrid_search(" + dataset +
                                      ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy'";
    return std::array<RejectedSearchOption, 13>{{
        {vector_prefix + ", k = 0)", "lance_vector_search requires k > 0"},
        {vector_prefix + ", k = -3)", "lance_vector_search requires k > 0"},
        {fts_prefix + ", k = 0)", "lance_fts requires k > 0"},
        {hybrid_prefix + ", k = 0)", "lance_hybrid_search requires k > 0"},
        {vector_prefix + ", nprobes = 0)", "lance_vector_search requires nprobes > 0"},
        {hybrid_prefix + ", nprobes = 0)", "lance_hybrid_search requires nprobes > 0"},
        {vector_prefix + ", refine_factor = 0)", "lance_vector_search requires refine_factor > 0"},
        {hybrid_prefix + ", refine_factor = 0)", "lance_hybrid_search requires refine_factor > 0"},
        {hybrid_prefix + ", oversample_factor = 0)",
         "lance_hybrid_search requires oversample_factor >= 1"},
        {hybrid_prefix + ", oversample_factor = -4)",
         "lance_hybrid_search requires oversample_factor >= 1"},
        {hybrid_prefix + ", alpha = -0.25)",
         "lance_hybrid_search requires alpha to be finite and within [0, 1]"},
        {hybrid_prefix + ", alpha = 1.25)",
         "lance_hybrid_search requires alpha to be finite and within [0, 1]"},
        {hybrid_prefix + ", alpha = CAST('nan' AS FLOAT))",
         "lance_hybrid_search requires alpha to be finite and within [0, 1]"},
    }};
  }();
  return rejected;
}

inline std::string BigannCopy(PlanFixture& fixture, const std::string& name) {
  Execute(fixture.Db(), "COPY (SELECT * FROM '" + LanceTestData("bigann_tiny/base.lance") +
                            "') TO " + fixture.Quoted(name) + " (FORMAT lance, mode 'overwrite')");
  return fixture.Quoted(name);
}

inline std::string KnnQuery16() {
  return "[0.32245764, 0.2814153, 0.08346437, 0.28065863, 0.2566661, -0.47035545, -0.9935358,"
         " 0.09578487, 0.000604047, -0.37332273, 0.12592472, -0.3458825, -0.2536356, -0.3673502,"
         " -0.68120277, 0.41665298]::FLOAT[16]";
}

struct AnnPlanExpectation {
  std::string index;
  std::string knn_k;
  std::string minimum_nprobes;
  std::string maximum_nprobes;
};

inline void RequireAnnPlan(duckdb::Connection& connection, const std::string& plan,
                           const AnnPlanExpectation& expected) {
  RequireFieldFragment(connection, plan, "Lance Plan (Bind)",
                       "ANNSubIndex: name=" + expected.index + ", k=" + expected.knn_k);
  RequireFieldFragment(connection, plan, "Lance Plan (Bind)",
                       "minimum_nprobes=" + expected.minimum_nprobes);
  if (!expected.maximum_nprobes.empty()) {
    RequireFieldFragment(connection, plan, "Lance Plan (Bind)",
                         "maximum_nprobes=Some(" + expected.maximum_nprobes + ")");
  }
}

inline void RequireFlatKnnPlan(duckdb::Connection& connection, const std::string& plan) {
  RequireFieldFragment(connection, plan, "Lance Plan (Bind)", "KNNVectorDistance");
}

struct IndexControlExpectation {
  std::string nprobes;
  std::string refine_factor;
  std::string use_index;
  std::string search_mode;
};

inline void RequireIndexControls(duckdb::Connection& connection, const std::string& plan,
                                 const IndexControlExpectation& expected) {
  if (!expected.search_mode.empty()) {
    RequireField(connection, plan, "Lance Search Mode", expected.search_mode);
  }
  RequireField(connection, plan, "Lance Nprobes", expected.nprobes);
  RequireField(connection, plan, "Lance Refine Factor", expected.refine_factor);
  RequireField(connection, plan, "Lance Use Index", expected.use_index);
}

struct IndexSummaryExpectation {
  std::vector<std::string> names;
  std::string type;
  std::string fields;
  std::optional<uint64_t> rows_indexed;
  std::string vector_metric;
  bool details_object;
};

inline void RequireIndexSummary(duckdb::Connection& connection, const std::vector<IndexRow>& rows,
                                const IndexSummaryExpectation& expected) {
  REQUIRE(!rows.empty());
  REQUIRE((IndexNames(rows) == expected.names));
  REQUIRE((rows.front().type == expected.type));
  REQUIRE((rows.front().fields == expected.fields));
  if (expected.rows_indexed.has_value()) {
    REQUIRE((rows.front().rows_indexed == *expected.rows_indexed));
  }
  if (!expected.vector_metric.empty()) {
    RequireVectorIndexMetric(connection, rows.front(), expected.vector_metric);
  }
  if (expected.details_object) {
    RequireIndexDetailsObject(rows.front());
  }
}

}
