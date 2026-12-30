#pragma once

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace ::hyleon::common::text;
using namespace ::hyleon::testing;

namespace hyleon::testing {

inline void RequireRows(duckdb::Connection& connection, const std::string& sql,
                        const std::vector<std::string>& expected) {
  const auto rendered = QueryRowsAsText(connection, sql);
  REQUIRE((rendered.size() == expected.size()));
  for (duckdb::idx_t row = 0; row < expected.size(); row++) {
    INFO("row " << row);
    REQUIRE((rendered[row] == expected[row]));
  }
}

inline int64_t ScalarCount(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireNoError(*result, "query failed: " + sql);
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->ColumnCount() == 1));
  return result->Collection().GetValue(0, 0).GetValue<int64_t>();
}

enum class PlanKind : uint8_t { Physical, Analyzed };

inline std::string ExplainPlan(duckdb::Connection& connection, PlanKind kind,
                               const std::string& sql) {
  const auto* const prefix =
      kind == PlanKind::Analyzed ? "EXPLAIN (ANALYZE, FORMAT JSON) " : "EXPLAIN (FORMAT JSON) ";
  auto result = connection.Query(prefix + sql);
  RequireNoError(*result, "explain failed: " + sql);
  REQUIRE((result->ColumnCount() == 2));
  REQUIRE((result->RowCount() == 1));
  const auto key = result->Collection().GetValue(0, 0).GetValue<std::string>();
  REQUIRE((key == (kind == PlanKind::Analyzed ? "analyzed_plan" : "physical_plan")));
  return result->Collection().GetValue(1, 0).GetValue<std::string>();
}

inline std::vector<std::string> PlanFields(duckdb::Connection& connection, const std::string& plan,
                                           const std::string& field) {
  auto result = connection.Query(duckdb::StringUtil::Format(
      "SELECT coalesce(json_extract_string(value, '$'), CAST(value AS VARCHAR)) "
      "FROM json_tree(CAST(%s AS JSON)) WHERE key = %s",
      SqlLiteral(plan), SqlLiteral(field)));
  RequireNoError(*result, "reading plan field failed: " + field);
  const auto& rows = result->Collection();
  std::vector<std::string> values;
  for (duckdb::idx_t row = 0; row < rows.Count(); row++) {
    const auto value = rows.GetValue(0, row);
    values.push_back(value.IsNull() ? std::string() : value.GetValue<std::string>());
  }
  return values;
}

inline std::string PlanField(duckdb::Connection& connection, const std::string& plan,
                             const std::string& field) {
  const auto values = PlanFields(connection, plan, field);
  INFO("value of " << field << " in plan:\n" << plan);
  REQUIRE(!values.empty());
  return values.front();
}

inline void RequirePositiveField(duckdb::Connection& connection, const std::string& plan,
                                 const std::string& field) {
  const auto text = PlanField(connection, plan, field);
  INFO("value of " << field << ": " << text);
  const auto digits = ::hyleon::common::text::IsDecimalIntegerText(text);
  REQUIRE(digits);
  REQUIRE((std::stoull(text) > 0));
}

inline void RequireField(duckdb::Connection& connection, const std::string& plan,
                         const std::string& field, const std::string& expected) {
  const auto text = PlanField(connection, plan, field);
  INFO("value of " << field << ": " << text);
  REQUIRE((text == expected));
}

inline void RequireFieldFragment(duckdb::Connection& connection, const std::string& plan,
                                 const std::string& field, const std::string& fragment) {
  const auto text = PlanField(connection, plan, field);
  INFO("value of " << field << ": " << text);
  REQUIRE((text.find(fragment) != std::string::npos));
}

inline void RequireFieldPresent(duckdb::Connection& connection, const std::string& plan,
                                const std::string& field) {
  const auto values = PlanFields(connection, plan, field);
  INFO("plan does not report " << field << ":\n" << plan);
  REQUIRE(!values.empty());
}

inline std::string AnalyzeProfile(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query("EXPLAIN ANALYZE (FORMAT text) " + sql);
  RequireNoError(*result, "analyze failed: " + sql);
  REQUIRE((result->ColumnCount() == 2));
  REQUIRE((result->RowCount() == 1));
  const auto key = result->Collection().GetValue(0, 0).GetValue<std::string>();
  REQUIRE((key == "analyzed_plan"));
  return result->Collection().GetValue(1, 0).GetValue<std::string>();
}

inline std::string ProfileField(const std::string& profile, const std::string& key) {
  const auto token = key + "=";
  auto position = profile.find(token);
  INFO("profile does not report " << key << ":\n" << profile);
  REQUIRE((position != std::string::npos));
  position += token.size();
  const auto end = profile.find_first_of(" \n", position);
  return profile.substr(position, end == std::string::npos ? end : end - position);
}

inline void RequireProfileFragment(const std::string& profile, const std::string& fragment) {
  INFO("profile:\n" << profile);
  REQUIRE((profile.find(fragment) != std::string::npos));
}

struct IndexRow {
  std::string name;
  std::string type;
  std::string fields;
  uint64_t rows_indexed = 0;
  uint64_t size_bytes = 0;
  bool has_details = false;
  std::string details;
};

inline std::vector<IndexRow> ShowIndexes(duckdb::Connection& connection,
                                         const std::string& target) {
  auto result = connection.Query("SHOW INDEXES FROM " + target);
  RequireNoError(*result, "SHOW INDEXES FROM " + target + " failed");
  std::vector<IndexRow> rows;
  for (auto& row : result->Collection().GetRows()) {
    IndexRow index;
    index.name = row.GetValue(0).ToString();
    index.type = row.GetValue(1).ToString();
    index.fields = row.GetValue(2).ToString();
    index.rows_indexed = static_cast<uint64_t>(row.GetValue(3).GetValue<int64_t>());
    index.size_bytes = static_cast<uint64_t>(row.GetValue(4).GetValue<int64_t>());
    index.has_details = !row.GetValue(5).IsNull();
    if (index.has_details) {
      index.details = row.GetValue(5).ToString();
    }
    rows.push_back(std::move(index));
  }
  return rows;
}

inline std::vector<std::string> IndexNames(const std::vector<IndexRow>& rows) {
  std::vector<std::string> names;
  names.reserve(rows.size());
  for (const auto& row : rows) {
    names.push_back(row.name);
  }
  return names;
}

inline std::string IndexDetailsField(duckdb::Connection& connection, const std::string& details,
                                     const std::string& json_path) {
  auto result = connection.Query(
      duckdb::StringUtil::Format("SELECT json_extract_string(CAST(%s AS JSON), %s)",
                                 SqlLiteral(details), SqlLiteral(json_path)));
  RequireNoError(*result, "reading " + json_path + " from index details failed");
  const auto& rows = result->Collection();
  REQUIRE((rows.Count() == 1));
  const auto value = rows.GetValue(0, 0);
  REQUIRE(!value.IsNull());
  return value.GetValue<std::string>();
}

inline void RequireIndexDetailsObject(const IndexRow& index) {
  INFO("index " << index.name);
  if (!index.has_details) {
    return;
  }
  REQUIRE(!index.details.empty());
  REQUIRE((index.details.front() == '{'));
  REQUIRE((index.details.back() == '}'));
}

inline void RequireVectorIndexMetric(duckdb::Connection& connection, const IndexRow& index,
                                     const std::string& expected_metric) {
  INFO("index " << index.name);
  REQUIRE(index.has_details);
  RequireIndexDetailsObject(index);
  const auto metric = IndexDetailsField(connection, index.details, "$.metric_type");
  INFO("details: " << index.details);
  REQUIRE((metric == expected_metric));
}

}