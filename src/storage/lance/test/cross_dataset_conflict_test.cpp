#include "catch.hpp"

#include <string>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::metadata;

namespace {

using duckdb::SerializationException;
using duckdb::string;
using ::hyleon::metadata::MetadataError;

}

TEST_CASE("every cross-dataset conflict carries the retry message and SQLSTATE 40001",
          "[cross_dataset_conflict]") {
  REQUIRE((LanceCrossDatasetConflictMessage() ==
           "Cross-dataset transaction conflict: retry the transaction (40001)"));
  try {
    ThrowLanceCrossDatasetConflict();
    FAIL("a cross-dataset conflict has to throw");
  } catch (const SerializationException& error) {
    const duckdb::ErrorData data(error);
    REQUIRE((data.RawMessage() == LanceCrossDatasetConflictMessage()));
    REQUIRE((data.Type() == duckdb::ExceptionType::SERIALIZATION));
  }
}

TEST_CASE("an optimistic conflict message is told apart from an ordinary Lance failure",
          "[cross_dataset_conflict]") {
  REQUIRE_NOTHROW(LanceThrowIfOptimisticConflict("Failed to append to Lance dataset"));
  REQUIRE_THROWS_AS(LanceThrowIfOptimisticConflict("Stale SSTable compaction in MemWAL"),
                    SerializationException);
  REQUIRE_THROWS_AS(LanceThrowIfOptimisticConflict("write failed: transaction conflict"),
                    SerializationException);
  REQUIRE_THROWS_AS(LanceThrowIfOptimisticConflict("commit rejected with 40001"),
                    SerializationException);
}

TEST_CASE("only a metadata serialization failure is a metadata conflict",
          "[cross_dataset_conflict]") {
  const MetadataError conflict("metadata: transaction conflict",
                               ::hyleon::common::failure::sqlstate::kSerializationFailure);
  const MetadataError missing("metadata: the table does not exist",
                              ::hyleon::common::failure::sqlstate::kUndefinedTable);
  const MetadataError plain("metadata: transaction is not prepared");
  REQUIRE(LanceIsMetadataConflict(conflict));
  REQUIRE(!LanceIsMetadataConflict(missing));
  REQUIRE(!LanceIsMetadataConflict(plain));
}
