#include "hyleon/metadata/metadata_write_policy.hpp"

#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace hyleon::metadata {

WriteExpectation::WriteExpectation(WriteOp operation, std::string_view kind, std::string_view what)
    : op(operation), object(kind), name(what) {}

WriteExpectation::WriteExpectation(WriteOp operation, std::string_view kind, std::string_view what,
                                   bool absent)
    : op(operation), object(kind), name(what), absent_is_done(absent) {}

namespace {

std::string Name(WriteExpectation expectation) {
  return expectation.name.empty() ? std::string("(unnamed)") : std::string(expectation.name);
}

std::string AlreadyExists(WriteExpectation expectation) {
  return std::string(expectation.object) + " \"" + Name(expectation) + "\" already exists";
}

std::string DoesNotExist(WriteExpectation expectation) {
  return std::string(expectation.object) + " \"" + Name(expectation) + "\" does not exist";
}

std::string LiveRowHoldsName(WriteExpectation expectation) {
  return "the " + std::string(expectation.object) + " \"" + Name(expectation) +
         "\" already exists: a live row still holds the name";
}

std::string UnchangedWithoutRow(WriteExpectation expectation) {
  return "the " + std::string(expectation.object) + " \"" + Name(expectation) +
         "\" could not be found: the write reported a change the store could not read back";
}

std::string VersionConflict(WriteExpectation expectation) {
  return "the " + std::string(expectation.object) + " \"" + Name(expectation) +
         "\" was changed concurrently: another statement moved the row this one targeted; "
         "retry the statement";
}

std::string PurgedLiveRow(WriteExpectation expectation) {
  return "the " + std::string(expectation.object) + " \"" + Name(expectation) +
         "\" is still live: only a row a drop left behind can be purged";
}

WriteFailure Failure(std::string message, bool retryable = false) {
  return {std::move(message), retryable};
}

std::optional<WriteFailure> CreateFailure(WriteResult result, WriteExpectation expectation) {
  switch (result) {
    case WriteResult::Changed:
      return std::nullopt;
    case WriteResult::Duplicate:
      return Failure(AlreadyExists(expectation), true);
    case WriteResult::Unchanged:
      return Failure(AlreadyExists(expectation));
    case WriteResult::NotFound:
      return Failure(UnchangedWithoutRow(expectation));
  }
  return Failure(UnchangedWithoutRow(expectation));
}

std::optional<WriteFailure> DropFailure(WriteResult result, WriteExpectation expectation) {
  if (expectation.absent_is_done &&
      (result == WriteResult::NotFound || result == WriteResult::Unchanged)) {
    return std::nullopt;
  }
  switch (result) {
    case WriteResult::Changed:
      return std::nullopt;
    case WriteResult::Duplicate:
      return Failure(LiveRowHoldsName(expectation), true);
    case WriteResult::Unchanged:
    case WriteResult::NotFound:
      return Failure(DoesNotExist(expectation));
  }
  return Failure(UnchangedWithoutRow(expectation));
}

std::optional<WriteFailure> PurgeFailure(WriteResult result, WriteExpectation expectation) {
  switch (result) {
    case WriteResult::Changed:
      return std::nullopt;
    case WriteResult::Duplicate:
      return Failure(LiveRowHoldsName(expectation), true);
    case WriteResult::Unchanged:
      return Failure(PurgedLiveRow(expectation));
    case WriteResult::NotFound:
      return Failure(DoesNotExist(expectation));
  }
  return Failure(UnchangedWithoutRow(expectation));
}

std::optional<WriteFailure> UpdateFailure(WriteResult result, WriteExpectation expectation) {
  switch (result) {
    case WriteResult::Changed:
      return std::nullopt;
    case WriteResult::Unchanged:
      return Failure(VersionConflict(expectation), true);
    case WriteResult::Duplicate:
      return Failure(LiveRowHoldsName(expectation), true);
    case WriteResult::NotFound:
      return Failure(DoesNotExist(expectation));
  }
  return Failure(UnchangedWithoutRow(expectation));
}

}

std::optional<WriteFailure> DescribeWriteFailure(WriteResult result,
                                                 const WriteExpectation& expectation) {
  switch (expectation.op) {
    case WriteOp::Create:
      return CreateFailure(result, expectation);
    case WriteOp::Drop:
      return DropFailure(result, expectation);
    case WriteOp::Purge:
      return PurgeFailure(result, expectation);
    case WriteOp::Update:
      return UpdateFailure(result, expectation);
  }
  return Failure(UnchangedWithoutRow(expectation));
}

void RequireChanged(WriteResult result, const WriteExpectation& expectation) {
  const auto failure = DescribeWriteFailure(result, expectation);
  if (!failure.has_value()) {
    return;
  }
  if (failure->retryable) {
    throw duckdb::TransactionException(failure->message);
  }
  throw duckdb::CatalogException(failure->message);
}

void RequireNothing(WriteResult result) {
  static_cast<void>(result);
}

bool ChangedOrUnchanged(WriteResult result) {
  return result == WriteResult::Changed || result == WriteResult::Unchanged;
}

bool ChangedOrRevived(WriteResult result) {
  return result != WriteResult::Duplicate;
}

}
