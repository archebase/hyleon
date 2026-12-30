#include "hyleon/testing/plan_fixture.hpp"

#include "hyleon/testing/lance_search_test_support.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <vector>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

void RequireUuidGroup(const std::string& uuid, size_t group, size_t& position, size_t width) {
  if (group > 0) {
    REQUIRE((uuid[position] == '-'));
    position++;
  }
  for (size_t digit = 0; digit < width; digit++, position++) {
    const auto character = uuid[position];
    const auto hexadecimal = (character >= '0' && character <= '9') ||
                             (character >= 'a' && character <= 'f') ||
                             (character >= 'A' && character <= 'F');
    INFO("character " << position << " of " << uuid);
    REQUIRE(hexadecimal);
  }
}

void RequirePartitionUuid(duckdb::Connection& connection, const std::string& plan) {
  const auto text = PlanField(connection, plan, "Lance Plan (Bind)");
  INFO("plan: " << text);
  const std::string token = "ANNIvfPartition: uuid=";
  const auto start = text.find(token);
  REQUIRE((start != std::string::npos));
  const auto begin = start + token.size();
  const auto end = text.find_first_of(", \"", begin);
  REQUIRE((end != std::string::npos));
  const auto uuid = text.substr(begin, end - begin);
  REQUIRE((uuid.size() == 36));
  const std::vector<size_t> groups = {8, 4, 4, 4, 12};
  size_t position = 0;
  for (size_t group = 0; group < groups.size(); group++) {
    RequireUuidGroup(uuid, group, position, groups[group]);
  }
}

namespace {

void RequireFtsIndexState(duckdb::Connection& db, const std::string& text_search,
                          const std::string& dataset, const std::string& table,
                          const auto& fts_index, const auto& rows) {
  REQUIRE((fts_index(text_search) == "(flat scan)"));
  REQUIRE((rows(text_search) == 2));

  Execute(db, "CREATE INDEX text_idx ON " + table + " USING INVERTED (text)");
  REQUIRE((fts_index(text_search) == "text_idx"));
  REQUIRE((rows(text_search) == 2));

  Execute(db, "DROP INDEX text_idx");
  REQUIRE((fts_index(text_search) == "(flat scan)"));
  REQUIRE((rows(text_search) == 2));

  Execute(db, "CREATE INDEX other_text_idx ON " + table + " USING INVERTED (other_text)");
  REQUIRE((fts_index(text_search) == "(flat scan)"));
  REQUIRE((fts_index("SELECT id FROM lance_fts(" + dataset + ", 'other_text', 'alpha', k = 10)") ==
           "other_text_idx"));
  Execute(db, "DROP INDEX other_text_idx");
}

void FillSearchDataset(duckdb::Connection& db, const std::string& dataset) {
  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, 'document one'::VARCHAR AS text, 'alpha'::VARCHAR AS other_text
  UNION ALL
  SELECT 2::BIGINT AS id, 'document two'::VARCHAR AS text, 'alpha beta'::VARCHAR AS other_text
  UNION ALL
  SELECT 3::BIGINT AS id, 'other text'::VARCHAR AS text, 'gamma'::VARCHAR AS other_text
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));
}

void FillHybridDataset(duckdb::Connection& db, const std::string& hybrid) {
  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, [0.1, 0.2, 0.3, 0.4]::FLOAT[4] AS vec, 'document one'::VARCHAR AS text
  UNION ALL
  SELECT 2::BIGINT AS id, [0.4, 0.3, 0.2, 0.1]::FLOAT[4] AS vec, 'document two'::VARCHAR AS text
  UNION ALL
  SELECT 3::BIGINT AS id, [0.9, 0.1, 0.1, 0.5]::FLOAT[4] AS vec, 'other text'::VARCHAR AS text
) TO )" + hybrid +
              PlanFixture::LanceWriteOptions("overwrite"));
}

}

TEST_CASE("a text search reports the inverted index it read, or the flat scan",
          "[search_assertions]") {
  PlanFixture fixture("search_fts_index");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("fts_db");

  const auto dataset = fixture.Quoted("lake/search_fts_index.lance");
  const auto hybrid = fixture.Quoted("lake/search_hybrid_index.lance");

  FillSearchDataset(db, dataset);
  Execute(db, "CREATE TABLE fts_db.public.search_fts_index LOCATION " + dataset);
  const std::string search_table = "fts_db.public.search_fts_index";

  const auto fts_index = [&](const std::string& sql) {
    return PlanField(db, ExplainPlan(db, PlanKind::Physical, sql), "Lance FTS Index");
  };
  const auto rows = [&](const std::string& sql) {
    return ScalarCount(db, "SELECT count(*) FROM (" + sql + ")");
  };
  const std::string text_search =
      "SELECT id FROM lance_fts(" + dataset + ", 'text', 'document', k = 10)";
  RequireFtsIndexState(db, text_search, dataset, search_table, fts_index, rows);

  FillHybridDataset(db, hybrid);
  Execute(db, "CREATE TABLE fts_db.public.search_hybrid_index LOCATION " + hybrid);
  const std::string hybrid_search =
      "SELECT id FROM lance_hybrid_search(" + hybrid +
      ", 'vec', [0.1, 0.2, 0.3, 0.4]::FLOAT[4], 'text', 'document', k = 2, use_index = false)";
  REQUIRE((fts_index(hybrid_search) == "(flat scan)"));
  REQUIRE((rows(hybrid_search) == 2));

  Execute(
      db,
      "CREATE INDEX hybrid_text_idx ON fts_db.public.search_hybrid_index USING INVERTED (text)");
  REQUIRE((fts_index(hybrid_search) == "hybrid_text_idx"));
}

namespace {

void RequireSearchArgumentErrors(duckdb::Connection& db) {
  REQUIRE((ExecuteExpectError(db,
                              "SELECT * FROM lance_vector_search('dummy_path.lance', 'vec', "
                              "[1.0]::FLOAT[1], k = 1)")
               .find("Failed to open Lance dataset: dummy_path.lance") != std::string::npos));
  const std::string empty_vector = "SELECT * FROM lance_vector_search('" +
                                   LanceTestData("test_data.lance") + "', 'vec', []::FLOAT[])";
  INFO("statement: " << empty_vector);
  REQUIRE(
      (ExecuteExpectError(db, empty_vector)
           .find("lance_vector_search requires a non-empty query vector") != std::string::npos));
}

void RequireSearchRows(duckdb::Connection& db, const std::string& dataset) {
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + dataset) == 5));

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM lance_fts(" + dataset +
                               ", 'text', 'puppy', k = 10)") == 2));
  RequireRows(db,
              "SELECT id FROM lance_fts(" + dataset +
                  ", 'text', 'puppy', k = 10, prefilter = true) WHERE label >= 3",
              {"3"});

  const std::string knn =
      "SELECT id FROM lance_vector_search(" + dataset + ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], ";
  RequireRows(db, knn + "k = 3, use_index = false) ORDER BY _distance", {"1", "2", "3"});
  RequireRows(db,
              knn +
                  "k = 10, prefilter = true, use_index = false) WHERE label >= 4"
                  " ORDER BY _distance",
              {"4", "5"});
  RequireRows(db, knn + "k = 3, refine_factor = 2, use_index = false) ORDER BY _distance",
              {"1", "2", "3"});
  RequireRows(db, knn + "k = 3, nprobes = 2, use_index = false) ORDER BY _distance",
              {"1", "2", "3"});
}

void RequireIndexedKnnControls(PlanFixture& fixture, duckdb::Connection& db,
                               const std::string& database) {
  const auto indexed = fixture.Quoted("lake/search_knn_indexed.lance");
  Execute(db, "COPY (SELECT * FROM '" + LanceTestData("bigann_tiny/base.lance") + "') TO " +
                  indexed + PlanFixture::LanceWriteOptions("overwrite"));
  const std::string indexed_table = database + ".public.search_knn_indexed";
  Execute(db, "CREATE TABLE " + indexed_table + " LOCATION " + indexed);
  Execute(db, "CREATE INDEX knn_vec_idx ON " + indexed_table +
                  " USING IVF_FLAT (vec) WITH (num_partitions=1, metric_type='l2')");
  const std::string query = KnnQuery16();
  const std::string indexed_search = "SELECT id FROM lance_vector_search(" + indexed + ", 'vec', " +
                                     query +
                                     ", k = 1, nprobes = 1, refine_factor = 2, use_index = true)";
  const auto indexed_plan = ExplainPlan(
      db, PlanKind::Physical,
      "SELECT id FROM lance_vector_search(" + indexed + ", 'vec', " + query +
          ", k = 1, nprobes = 1, refine_factor = 2, use_index = true, explain_verbose = true)");
  RequireIndexControls(
      db, indexed_plan,
      {.nprobes = "1", .refine_factor = "2", .use_index = "true", .search_mode = ""});
  RequireAnnPlan(
      db, indexed_plan,
      {.index = "knn_vec_idx", .knn_k = "2", .minimum_nprobes = "1", .maximum_nprobes = "1"});
  RequirePartitionUuid(db, indexed_plan);
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + indexed_search + ")") == 1));

  struct VectorFixture {
    std::string name;
    std::string column_type;
    std::string query_type;
  };
  const std::array<VectorFixture, 3> vector_fixtures = {
      {{"knn_array_f32.lance", "FLOAT[3]", "FLOAT[3]"},
       {"knn_array_f64.lance", "DOUBLE[3]", "DOUBLE[3]"},
       {"knn_list_f32.lance", "FLOAT[]", "FLOAT[3]"}}};
  for (const auto& vector_fixture : vector_fixtures) {
    INFO("fixture: " << vector_fixture.name);
    const auto vector_dataset = fixture.Quoted(vector_fixture.name);
    Execute(db,
            R"(COPY (
  SELECT * FROM (VALUES
    (1::BIGINT, 'duck'::VARCHAR, [0.9, 0.7, 0.1]::)" +
                vector_fixture.column_type + R"(),
    (2::BIGINT, 'horse'::VARCHAR, [0.3, 0.1, 0.5]::)" +
                vector_fixture.column_type + R"(),
    (3::BIGINT, 'dragon'::VARCHAR, [0.5, 0.2, 0.7]::)" +
                vector_fixture.column_type + R"()
  ) AS t(id, animal, vec)
) TO )" + vector_dataset +
                PlanFixture::LanceWriteOptions("overwrite"));
    RequireRows(db,
                "SELECT id FROM lance_vector_search(" + vector_dataset +
                    ", 'vec', [0.8, 0.7, 0.2]::" + vector_fixture.query_type +
                    ", k = 1, use_index = false) ORDER BY _distance",
                {"1"});
  }
}

void RequireHybridSearchControls(PlanFixture& fixture, duckdb::Connection& db,
                                 const std::string& dataset, const std::string& database) {
  const std::string hybrid_prefix =
      "SELECT id FROM lance_hybrid_search(" + dataset +
      ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 3, prefilter = false,"
      " oversample_factor = 4";
  RequireRows(db, hybrid_prefix + ", alpha = 0.5) ORDER BY _hybrid_score DESC", {"1", "3", "2"});
  RequireRows(db, hybrid_prefix + ") ORDER BY _hybrid_score DESC", {"1", "3", "2"});
  RequireRows(db,
              hybrid_prefix +
                  ", nprobes = 2, refine_factor = 2, use_index = false, alpha = 0.5)"
                  " ORDER BY _hybrid_score DESC",
              {"1", "3", "2"});

  const auto indexed_hybrid = fixture.Quoted("lake/search_hybrid_indexed.lance");
  Execute(db, "COPY (SELECT * FROM " + dataset + ") TO " + indexed_hybrid +
                  PlanFixture::LanceWriteOptions("overwrite"));
  const std::string hybrid_table = database + ".public.search_hybrid_indexed";
  Execute(db, "CREATE TABLE " + hybrid_table + " LOCATION " + indexed_hybrid);
  Execute(db, "CREATE INDEX hybrid_vec_idx ON " + hybrid_table +
                  " USING IVF_FLAT (vec) WITH (num_partitions=1, metric_type='l2')");
  Execute(db, "CREATE INDEX hybrid_text_idx ON " + hybrid_table + " USING INVERTED (text)");
  const std::string hybrid_controls =
      "SELECT id FROM lance_hybrid_search(" + indexed_hybrid +
      ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 3, nprobes = 1,"
      " refine_factor = 2, alpha = 0.5, oversample_factor = 4";
  const auto indexed_plan_used =
      ExplainPlan(db, PlanKind::Physical, hybrid_controls + ", use_index = true)");
  RequireIndexControls(
      db, indexed_plan_used,
      {.nprobes = "1", .refine_factor = "2", .use_index = "true", .search_mode = "hybrid"});
  const auto indexed_plan_unused =
      ExplainPlan(db, PlanKind::Physical, hybrid_controls + ", use_index = false)");
  RequireField(db, indexed_plan_unused, "Lance Search Mode", "hybrid");
  RequireField(db, indexed_plan_unused, "Lance Use Index", "false");
  RequireRows(db, hybrid_controls + ", use_index = true) ORDER BY _hybrid_score DESC",
              {"1", "3", "2"});
}

void RequireNamespaceBackedSearch(duckdb::Connection& db) {
  const std::string attached = "search_ns.public.search_test_data";
  Execute(db, "ATTACH '" + SourceDataset("src/storage/lance/test/data") +
                  "' AS search_ns (TYPE LANCE)");
  Execute(db, "USE search_ns");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM lance_fts('" + attached +
                               "', 'text', 'puppy', k = 10)") == 2));
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM lance_fts('search_test_data', 'text', 'puppy',"
                       " k = 10)") == 2));
  RequireRows(db,
              "SELECT id FROM lance_fts('" + attached +
                  "', 'text', 'puppy', k = 10, filter = 'label >= 3')",
              {"3"});
  REQUIRE(
      (ExecuteExpectError(db, "SELECT id FROM lance_fts('" + attached +
                                  "', 'text', 'puppy', k = 10, prefilter = true) WHERE label >= 3")
           .find("lance_fts requires explicit filter when prefilter=true on namespace-backed "
                 "tables") != std::string::npos));
  RequireRows(db,
              "SELECT id FROM lance_fts('" + attached +
                  "', 'text', 'puppy', k = 10, prefilter = true, filter = 'label >= 3')",
              {"3"});

  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + attached +
                  "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 3, use_index = false)"
                  " ORDER BY _distance",
              {"1", "2", "3"});
  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + attached +
                  "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 10, use_index = false,"
                  " filter = 'label >= 4') ORDER BY _distance",
              {"4", "5"});
  REQUIRE((ExecuteExpectError(db, "SELECT id FROM lance_vector_search('" + attached +
                                      "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 10,"
                                      " prefilter = true, use_index = false) WHERE label >= 4")
               .find("lance_vector_search requires explicit filter when prefilter=true on "
                     "namespace-backed tables") != std::string::npos));
  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + attached +
                  "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 10, prefilter = true,"
                  " use_index = false, filter = 'label >= 4') ORDER BY _distance",
              {"4", "5"});

  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + attached +
                  "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 1, use_index = false)"
                  " ORDER BY _distance",
              {"1"});
  RequireRows(db,
              "SELECT CAST(vec AS VARCHAR) FROM lance_vector_search('" + attached +
                  "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 1, use_index = false)"
                  " ORDER BY _distance",
              {"[0.0, 0.0, 0.0, 0.0]"});
  RequireRows(db,
              "SELECT id FROM lance_vector_search('search_test_data', 'vec',"
              " [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 3, use_index = false) ORDER BY _distance",
              {"1", "2", "3"});
  for (const std::string& table : {attached, std::string("search_test_data")}) {
    INFO("table: " << table);
    RequireRows(db,
                "SELECT id FROM lance_hybrid_search('" + table +
                    "', 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 3,"
                    " prefilter = false, alpha = 0.5, oversample_factor = 4)"
                    " ORDER BY _hybrid_score DESC",
                {"1", "3", "2"});
  }
  Execute(db, "USE memory");
  Execute(db, "DETACH search_ns");
}

}

TEST_CASE("the search functions reject bad arguments and report the controls they ran with",
          "[search_assertions]") {
  PlanFixture fixture("search_functions");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("search_db");

  RequireSearchArgumentErrors(db);

  const auto dataset = "'" + LanceTestData("search_test_data.lance") + "'";
  RequireSearchRows(db, dataset);
  RequireIndexedKnnControls(fixture, db, "search_db");
  RequireHybridSearchControls(fixture, db, dataset, "search_db");
  RequireNamespaceBackedSearch(db);
}

TEST_CASE("an HNSW index plan names the index and its recall grows with the probe count",
          "[search_assertions]") {
  PlanFixture fixture("search_hnsw");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("hnsw_db");

  const auto dataset = fixture.Quoted("lake/hnsw_index.lance");
  Execute(db, "COPY (SELECT * FROM '" + LanceTestData("ivf_pq_tiny/base.lance") + "') TO " +
                  dataset + PlanFixture::LanceWriteOptions("overwrite"));
  const std::string hnsw_table = "hnsw_db.public.hnsw_index";
  Execute(db, "CREATE TABLE " + hnsw_table + " LOCATION " + dataset);
  Execute(db, "CREATE INDEX hnsw_idx ON " + hnsw_table +
                  " USING IVF_HNSW_FLAT (vec) WITH (num_partitions=128, metric_type='l2')");

  const std::vector<std::string> queries = {
      "[-1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674,"
      " -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681,"
      " 0.23738746]::FLOAT[16]",
      "[0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441,"
      " -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473,"
      " 0.009700754, -0.79134035]::FLOAT[16]",
      "[-0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665,"
      " 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651,"
      " 0.79704297, -0.46419957]::FLOAT[16]",
      "[0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763,"
      " 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428,"
      " 0.474146, -0.68741906]::FLOAT[16]",
  };

  const auto search = [&](const std::string& target, int query, int nprobes) {
    return "lance_vector_search(" + target + ", 'vec', " + queries[query] +
           ", k = 10, use_index = true, nprobes = " + std::to_string(nprobes) + ")";
  };
  const auto exact = [&](int query) {
    return "lance_vector_search(" + dataset + ", 'vec', " + queries[query] +
           ", k = 10, use_index = false)";
  };
  const auto recall = [&](const std::string& target, int nprobes) {
    std::string sum;
    for (size_t query = 0; query < queries.size(); query++) {
      sum += (query == 0 ? "" : " + ") + std::string("(SELECT count(*) FROM recall_gt g") +
             " JOIN " + search(target, static_cast<int>(query), nprobes) +
             " r ON g.qid = " + std::to_string(query) + " AND g.id = r.id)";
    }
    return sum;
  };

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + search(dataset, 0, 8)) == 10));
  const auto plan =
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT id FROM lance_vector_search(" + dataset + ", 'vec', " + queries[0] +
                      ", k = 10, nprobes = 8, use_index = true,"
                      " explain_verbose = true)");
  RequireFieldFragment(db, plan, "Lance Plan (Bind)", "ANNSubIndex: name=hnsw_idx");
  RequirePartitionUuid(db, plan);

  std::string ground_truth = "CREATE TEMP TABLE recall_gt AS ";
  for (size_t query = 0; query < queries.size(); query++) {
    ground_truth += (query == 0 ? "" : " UNION ALL ") + std::string("SELECT ") +
                    std::to_string(query) + " AS qid, id FROM " + exact(static_cast<int>(query));
  }
  Execute(db, ground_truth);
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM recall_gt") == 40));

  RequireRows(db, "SELECT " + recall(dataset, 128) + " >= 36", {"true"});
  RequireRows(db, "SELECT (" + recall(dataset, 1) + ") < (" + recall(dataset, 16) + ")", {"true"});
  RequireRows(db,
              "SELECT (" + recall(dataset, 128) + ") > (" +
                  recall("'" + LanceTestData("ivf_pq_tiny/base.lance") + "'", 128) + ")",
              {"true"});
}

}
