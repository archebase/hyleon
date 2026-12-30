#include "hyleon/testing/plan_fixture.hpp"

#include "hyleon/testing/lance_search_test_support.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

std::string QueryVector(const std::string& value) {
  std::string list = "[";
  for (int component = 0; component < 16; component++) {
    list += component == 0 ? value : ", " + value;
  }
  return list + "]::FLOAT[16]";
}

TEST_CASE("ALTER TABLE rewrites a list vector into a fixed-size array before indexing it",
          "[index_assertions]") {
  PlanFixture fixture("dml_alter_table_vector_schema_evolution");
  auto& db = fixture.Db();

  fixture.CreateRegistryDatabase("alter_vector_db");
  Execute(db, "COPY (SELECT * FROM " + SqlLiteral(LanceTestData("issue184_list_float.lance")) +
                  ") TO " + fixture.Quoted("lake/public/vector_schema_evolution.lance") +
                  " (FORMAT lance, mode 'overwrite', normalize_vectors false)");
  Execute(db, "CREATE TABLE alter_vector_db.public.vector_schema_evolution LOCATION " +
                  fixture.Quoted("lake/public/vector_schema_evolution.lance"));
  const std::string table = "alter_vector_db.public.vector_schema_evolution";

  RequireRows(db, "SELECT typeof(embedding) FROM " + table + " LIMIT 1", {"FLOAT[]"});
  Execute(db, "ALTER TABLE " + table + " ALTER COLUMN embedding TYPE FLOAT[3]");
  RequireRows(db, "SELECT typeof(embedding) FROM " + table + " LIMIT 1", {"FLOAT[3]"});

  Execute(db, "CREATE INDEX issue184_embedding_idx ON " + table +
                  " USING IVF_FLAT (embedding)"
                  " WITH (num_partitions=1, metric_type='cosine')");

  const auto indexes = ShowIndexes(db, table);
  RequireIndexSummary(db, indexes,
                      {.names = {"issue184_embedding_idx"},
                       .type = "IVF_FLAT",
                       .fields = "embedding",
                       .rows_indexed = std::nullopt,
                       .vector_metric = "COSINE",
                       .details_object = false});
  REQUIRE((indexes.front().rows_indexed > 0));

  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + table +
                  "', 'embedding', [0.1, 0.2, 0.31]::FLOAT[3], k = 1, use_index = true)"
                  " ORDER BY _distance, id",
              {"1"});
}

TEST_CASE("a vector index covers the rows it was built on, across appends, updates and deletes",
          "[index_assertions]") {
  PlanFixture fixture("index_lifecycle");
  auto& db = fixture.Db();

  fixture.CreateCatalog("lifecycle_db",
                        "CREATE TABLE lifecycle_db.public.index_lifecycle AS SELECT * FROM " +
                            SqlLiteral(LanceTestData("bigann_tiny/base.lance")));
  const std::string table = "lifecycle_db.public.index_lifecycle";

  Execute(db, "CREATE INDEX vec_idx ON " + table + " USING IVF_FLAT (vec)" +
                  " WITH (num_partitions=4, metric_type='l2')");

  const auto listed_index = [&]() {
    const auto indexes = ShowIndexes(db, table);
    REQUIRE((indexes.size() == 1));
    RequireIndexSummary(db, indexes,
                        {.names = {"vec_idx"},
                         .type = "IVF_FLAT",
                         .fields = "vec",
                         .rows_indexed = std::nullopt,
                         .vector_metric = "L2",
                         .details_object = false});
    return indexes[0];
  };
  REQUIRE((listed_index().rows_indexed == 2048));

  Execute(db,
          "INSERT INTO " + table +
              " SELECT"
              " 2048 + i AS id,"
              " 1::TINYINT AS label,"
              " 0::INTEGER AS bucket,"
              " list_transform(range(0, 16), lambda j: (100.0 + i * 0.01)::FLOAT)::FLOAT[16] AS "
              "vec"
              " FROM range(256) t(i)");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + table) == 2304));
  REQUIRE((listed_index().rows_indexed == 2048));

  REQUIRE((ScalarCount(db, "SELECT id FROM lance_vector_search('" + table + "', 'vec', " +
                               QueryVector("100.0") + ", k = 1, use_index = true)") == 2048));
  REQUIRE((ScalarCount(db, "SELECT id FROM lance_vector_search('" + table + "', 'vec', " +
                               QueryVector("100.0") + ", k = 1, use_index = false)") == 2048));

  Execute(db, "UPDATE " + table + " SET label = 2 WHERE id = 2048");
  RequireRows(db,
              "SELECT t.id, t.label FROM lance_vector_search('" + table + "', 'vec', " +
                  QueryVector("100.0") + ", k = 1, use_index = true) t",
              {"2048|2"});

  Execute(db, "MERGE INTO " + table +
                  " AS t USING (SELECT 2049 AS id, 3::TINYINT AS label) AS src"
                  " ON t.id = src.id"
                  " WHEN MATCHED THEN UPDATE SET label = src.label");
  RequireRows(db,
              "SELECT t.id, t.label FROM lance_vector_search('" + table + "', 'vec', " +
                  QueryVector("100.01") + ", k = 1, use_index = true) t",
              {"2049|3"});

  Execute(db, "DELETE FROM " + table + " WHERE id = 2048");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + table + " WHERE id = 2048") == 0));

  Execute(db, "CREATE INDEX vec_idx WITH (mode = 'retrain')");
  REQUIRE((listed_index().rows_indexed == 2303));
}

void RequireNestedStructIndexPaths(duckdb::Connection& db, const std::string& nested) {
  const auto indexes = ShowIndexes(db, nested);
  REQUIRE((IndexNames(indexes) == std::vector<std::string>{"dotted_literal_idx", "left_value_idx",
                                                           "path_backtick_idx", "path_comma_idx",
                                                           "path_paren_idx"}));
  const std::vector<std::string> expected_paths = {"dotted.`literal.dot`", "left_struct.value",
                                                   "escaped.`a``b`", "escaped.`a,b`",
                                                   "escaped.`a)b`"};
  for (size_t index = 0; index < indexes.size(); index++) {
    INFO("path of index " << indexes[index].name << ": " << indexes[index].fields);
    REQUIRE((indexes[index].fields == expected_paths[index]));
    REQUIRE((indexes[index].rows_indexed == 8));
    RequireIndexDetailsObject(indexes[index]);
  }
}

void RequireUntrainedIndexAccepted(duckdb::Connection& db, const std::string& untrained) {
  Execute(db, "CREATE INDEX label_idx_untrained ON " + untrained +
                  " USING BTREE (label) WITH (train=false)");
  REQUIRE(
      (IndexNames(ShowIndexes(db, untrained)) == std::vector<std::string>{"label_idx_untrained"}));
}

void RequireInvertedIndexOnText(duckdb::Connection& db, const std::string& text) {
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM lance_fts('" + text +
                               "', 'text', 'document', k = 10)") == 2));
  RequireIndexSummary(db, ShowIndexes(db, text),
                      {.names = {"text_idx"},
                       .type = "INVERTED",
                       .fields = "text",
                       .rows_indexed = 3,
                       .vector_metric = "",
                       .details_object = true});
}

TEST_CASE("index DDL creates, lists and drops the indexes of a table", "[index_assertions]") {
  PlanFixture fixture("index_ddl");
  auto& db = fixture.Db();

  fixture.CreateCatalog("index_ddl_db",
                        "CREATE TABLE index_ddl_db.public.index_ddl_base AS SELECT * FROM " +
                            SqlLiteral(LanceTestData("bigann_tiny/base.lance")));
  const std::string base = "index_ddl_db.public.index_ddl_base";

  REQUIRE(ShowIndexes(db, base).empty());

  Execute(db, "CREATE INDEX vec_idx ON " + base + " USING IVF_FLAT (vec)" +
                  " WITH (num_partitions=1, metric_type='l2')");
  const auto base_indexes = ShowIndexes(db, base);
  RequireIndexSummary(db, base_indexes,
                      {.names = {"vec_idx"},
                       .type = "IVF_FLAT",
                       .fields = "vec",
                       .rows_indexed = 2048,
                       .vector_metric = "L2",
                       .details_object = false});
  REQUIRE((base_indexes.front().size_bytes > 0));

  Execute(db, "CREATE INDEX label_btree_idx ON " + base + " USING BTREE (label)");
  RequireIndexSummary(db, ShowIndexes(db, base),
                      {.names = {"label_btree_idx", "vec_idx"},
                       .type = "BTREE",
                       .fields = "label",
                       .rows_indexed = 2048,
                       .vector_metric = "",
                       .details_object = true});

  Execute(db, "CREATE INDEX label_btree_idx_1 ON " + base + " USING BTREE (label)");
  REQUIRE((IndexNames(ShowIndexes(db, base)) ==
           std::vector<std::string>{"label_btree_idx", "label_btree_idx_1", "vec_idx"}));
  Execute(db, "DROP INDEX label_btree_idx_1");
  REQUIRE((IndexNames(ShowIndexes(db, base)) ==
           std::vector<std::string>{"label_btree_idx", "vec_idx"}));

  const std::string query = KnnQuery16();
  const auto ann_plan = ExplainPlan(
      db, PlanKind::Physical,
      "SELECT id FROM lance_vector_search('" + base + "', 'vec', " + query +
          ", k = 1, nprobes = 2, refine_factor = 3, use_index = true, explain_verbose = true)");
  RequireAnnPlan(
      db, ann_plan,
      {.index = "vec_idx", .knn_k = "3", .minimum_nprobes = "2", .maximum_nprobes = "2"});

  const auto flat_plan =
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT id FROM lance_vector_search('" + base + "', 'vec', " + query +
                      ", k = 1, use_index = false, explain_verbose = true)");
  RequireFlatKnnPlan(db, flat_plan);

  REQUIRE((ScalarCount(db,
                       "WITH got AS ("
                       "  SELECT r.id AS id FROM lance_vector_search('" +
                           base + "', 'vec', " + query +
                           ", k = 10, use_index = true) r"
                           "  ORDER BY r._distance, r.id LIMIT 1"
                           "), exp AS ("
                           "  SELECT id FROM '" +
                           LanceTestData("bigann_tiny/groundtruth_all_top10.lance") +
                           "' WHERE qid = 0"
                           ") SELECT count(*) FROM got WHERE id IN (SELECT id FROM exp)") == 1));

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + base + " WHERE label = 1") == 256));
  RequirePositiveField(
      db, ExplainPlan(db, PlanKind::Physical, "SELECT count(*) FROM " + base + " WHERE label = 1"),
      "Lance Exec IR Bytes");
  RequireField(
      db,
      ExplainPlan(db, PlanKind::Physical, "SELECT count(*) FROM " + base + " WHERE label % 2 = 1"),
      "Lance Pushed Filter Parts", "0");

  Execute(db,
          R"(CREATE TABLE index_ddl_db.public.index_ddl_nested AS SELECT
  {'value': i, 'same': i + 10} AS left_struct,
  {'value': i * 2, 'same': i + 20} AS right_struct,
  {'literal.dot': i + 100} AS dotted,
  {'a,b': i + 200, 'a)b': i + 300, 'a`b': i + 400} AS escaped
  FROM range(8) tbl(i))");
  const std::string nested = "index_ddl_db.public.index_ddl_nested";

  Execute(db, "CREATE INDEX left_value_idx ON " + nested + " USING BTREE (left_struct.value)");
  Execute(db,
          "CREATE INDEX dotted_literal_idx ON " + nested + " USING BTREE (dotted.`literal.dot`)");
  Execute(db, "CREATE INDEX path_comma_idx ON " + nested + " USING BTREE (escaped.`a,b`)");
  Execute(db, "CREATE INDEX path_paren_idx ON " + nested + " USING BTREE (escaped.`a)b`)");
  Execute(db, "CREATE INDEX path_backtick_idx ON " + nested + " USING BTREE (escaped.`a``b`)");

  RequireNestedStructIndexPaths(db, nested);

  RequirePositiveField(
      db,
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT count(*) FROM " + nested + " WHERE right_struct.value = 4"),
      "Lance Exec IR Bytes");
  Execute(db, "CREATE INDEX right_value_idx ON " + nested +
                  " USING BTREE (index_ddl_nested.right_struct.value)");
  REQUIRE((IndexNames(ShowIndexes(db, nested)) ==
           std::vector<std::string>{"dotted_literal_idx", "left_value_idx", "path_backtick_idx",
                                    "path_comma_idx", "path_paren_idx", "right_value_idx"}));
  RequirePositiveField(
      db,
      ExplainPlan(db, PlanKind::Analyzed,
                  "SELECT count(*) FROM " + nested + " WHERE right_struct.value = 4"),
      "Lance Exec IR Bytes");
  const auto ambiguous = ExecuteExpectError(
      db, "CREATE INDEX ambiguous_leaf_idx ON " + nested + " USING BTREE (value)");
  REQUIRE((ambiguous.find("Failed to apply Lance index change") != std::string::npos));

  Execute(db, "CREATE TABLE index_ddl_db.public.index_ddl_untrained AS SELECT * FROM " +
                  SqlLiteral(LanceTestData("bigann_tiny/base.lance")));
  RequireUntrainedIndexAccepted(db, "index_ddl_db.public.index_ddl_untrained");

  Execute(db,
          R"(CREATE TABLE index_ddl_db.public.index_ddl_docs AS SELECT
  1::BIGINT AS id, 'document one'::VARCHAR AS text
  UNION ALL SELECT 2::BIGINT, 'document two'
  UNION ALL SELECT 3::BIGINT, 'other text')");
  const std::string text = "index_ddl_db.public.index_ddl_docs";
  Execute(db, "CREATE INDEX text_idx ON " + text + " USING INVERTED (text)");
  RequireInvertedIndexOnText(db, text);

  Execute(db, "DROP INDEX text_idx");
  REQUIRE(ShowIndexes(db, text).empty());
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM lance_fts('" + text +
                               "', 'text', 'document', k = 10)") == 2));
}

TEST_CASE("a table declared with a fixed-size vector column is searchable with KNN and ANN",
          "[index_assertions]") {
  PlanFixture fixture("fixed_size_vector_column");
  auto& db = fixture.Db();

  fixture.CreateCatalog("fixed_db",
                        "CREATE TABLE fixed_db.public.vectors (id BIGINT, embedding FLOAT[8])");
  Execute(db,
          "INSERT INTO fixed_db.public.vectors "
          "SELECT i, [i::FLOAT, 0, 0, 0, 0, 0, 0, 0] FROM range(0, 512) t(i)");
  Execute(db, "CREATE TABLE fixed_db.public.variable (id BIGINT, embedding DOUBLE[])");
  Execute(db, "INSERT INTO fixed_db.public.variable VALUES (1, [0.1, 0.2]), (2, [0.3, 0.4])");

  const std::string fixed = "fixed_db.public.vectors";
  const std::string variable = "fixed_db.public.variable";
  const std::string query = "[10, 0, 0, 0, 0, 0, 0, 0]";

  RequireRows(db, "SELECT typeof(embedding) FROM " + fixed + " LIMIT 1", {"FLOAT[8]"});
  RequireRows(db,
              "SELECT id FROM lance_vector_search('" + fixed + "', 'embedding', " + query +
                  ", k = 3) ORDER BY _distance, id",
              {"10", "9", "11"});

  const auto list_error = ExecuteExpectError(
      db, "SELECT * FROM lance_vector_search('" + variable + "', 'embedding', [0.1, 0.2], k = 1)");
  INFO("variable-length vector search error: " << list_error);
  REQUIRE((list_error.find("variable-length list") != std::string::npos));
  REQUIRE((list_error.find("FLOAT[512]") != std::string::npos));

  Execute(db, "CREATE INDEX fsv_idx ON " + fixed +
                  " USING IVF_PQ (embedding) WITH (num_partitions=4, num_sub_vectors=2)");
  RequireIndexSummary(db, ShowIndexes(db, fixed),
                      {.names = {"fsv_idx"},
                       .type = "IVF_PQ",
                       .fields = "embedding",
                       .rows_indexed = 512,
                       .vector_metric = "",
                       .details_object = false});

  const auto ann_plan =
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT id FROM lance_vector_search('" + fixed + "', 'embedding', " + query +
                      ", k = 1, nprobes = 2, use_index = true, explain_verbose = true)");
  RequireField(db, ann_plan, "Lance Search Backend", "dataset_scan");
  RequireAnnPlan(db, ann_plan,
                 {.index = "fsv_idx", .knn_k = "1", .minimum_nprobes = "2", .maximum_nprobes = ""});

  const auto flat_plan =
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT id FROM lance_vector_search('" + fixed + "', 'embedding', " + query +
                      ", k = 1, use_index = false, explain_verbose = true)");
  RequireFlatKnnPlan(db, flat_plan);
}

}
