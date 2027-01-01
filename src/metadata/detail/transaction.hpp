#pragma once

#include "failure.hpp"
#include "format.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "sql_metadata.hpp"

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

namespace hyleon::metadata {

inline constexpr std::string_view kRollbackStatement = "ROLLBACK";

inline constexpr std::string_view kCommitStatement = "COMMIT";

enum class MetadataTransactionState : std::uint8_t { Idle, Active, Failed, Unknown };

inline const char* MetadataTransactionStateName(MetadataTransactionState state) {
  switch (state) {
    case MetadataTransactionState::Idle:
      return "idle";
    case MetadataTransactionState::Active:
      return "active";
    case MetadataTransactionState::Failed:
      return "failed";
    case MetadataTransactionState::Unknown:
      return "unknown";
  }
  return "unknown";
}

inline bool MetadataTransactionNeedsRecovery(MetadataTransactionState state) {
  return state != MetadataTransactionState::Idle;
}

inline constexpr std::string_view kMetadataTransactionName = "metadata";

inline constexpr std::string_view kDuckdbTransactionName = "duckdb";

inline constexpr std::string_view kPostgresTransactionName = "postgres";

template <class Backend, class Body>
void RunMetadataTransaction(Backend& backend, Body&& body) {
  if (backend.InSessionTransaction()) {
    std::forward<Body>(body)();
    return;
  }
  backend.Execute(backend.TransactionBeginStatement());
  try {
    std::forward<Body>(body)();
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    const ::hyleon::common::FailureReport original =
        ::hyleon::common::DescribeCaughtException("metadata: the transaction body failed");
    const ::hyleon::common::FailureReport cleanup = backend.CleanupTransaction();
    if (::hyleon::common::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    if (!cleanup.message.empty()) {
      const ::hyleon::common::FailureReport merged =
          MergeTransactionFailure(original, kMetadataTransactionName, cleanup, cleanup.sqlstate);
      throw MetadataError(merged.message, merged.sqlstate);
    }
    throw;
  }
  std::string commit_failure;
  if (!backend.TryExecuteCommit(commit_failure)) {
    const ::hyleon::common::FailureReport cleanup = backend.CleanupTransaction();
    const std::string message =
        "metadata: cannot commit the metadata transaction: " + commit_failure;
    const std::string_view commit_sqlstate = TransactionFailureSqlstate(commit_failure);
    const ::hyleon::common::FailureReport merged = MergeTransactionFailure(
        ::hyleon::common::FailureReport{message, std::string(commit_sqlstate)},
        kMetadataTransactionName, cleanup, commit_sqlstate);
    throw MetadataError(merged.message, merged.sqlstate);
  }
}

template <class TryCommit, class Cleanup, class Deactivate>
void CommitMetadataSessionTransaction(TryCommit&& try_commit, Cleanup&& cleanup,
                                      Deactivate&& deactivate, std::string_view transaction_name) {
  std::string failure;
  if (!try_commit(failure)) {
    std::forward<Deactivate>(deactivate)();
    const ::hyleon::common::FailureReport report = cleanup();
    const ::hyleon::common::FailureReport merged = MergeTransactionFailure(
        ::hyleon::common::FailureReport{
            "metadata: cannot commit the session transaction: " + failure,
            std::string(TransactionFailureSqlstate(failure))},
        transaction_name, report, report.sqlstate);
    throw MetadataError(merged.message, merged.sqlstate);
  }
  std::forward<Deactivate>(deactivate)();
}

template <class Cleanup, class Deactivate>
void RollbackMetadataSessionTransaction(Cleanup&& cleanup, Deactivate&& deactivate) {
  std::forward<Deactivate>(deactivate)();
  const ::hyleon::common::FailureReport report = cleanup();
  if (!report.message.empty()) {
    throw MetadataError(report.message, report.sqlstate);
  }
}

template <class ReadById, class RenameRow, class InTransaction>
TableUpdateResult SwapTablesShared(int64_t first_id, int64_t second_id, int64_t first_version,
                                   int64_t second_version, ReadById read_by_id,
                                   RenameRow rename_row, InTransaction in_transaction) {
  TableInfo first;
  TableInfo second;
  if (!read_by_id(first_id, first) || !read_by_id(second_id, second)) {
    return TableUpdateResult::NotFound;
  }
  if (first.version != first_version || second.version != second_version) {
    return TableUpdateResult::VersionConflict;
  }
  const auto temporary =
      "__hyleon_swap_" + std::to_string(first_id) + "_" + std::to_string(second_id);
  bool conflicted = false;
  try {
    in_transaction([&]() {
      if (!rename_row(first_id, temporary, first_version) ||
          !rename_row(second_id, first.name, second_version) ||
          !rename_row(first_id, second.name, first_version + 1)) {
        conflicted = true;
        throw MetadataError("metadata: the swap lost a version");
      }
    });
  } catch (const MetadataError&) {
    if (!conflicted) {
      throw;
    }
    return TableUpdateResult::VersionConflict;
  }
  return TableUpdateResult::Updated;
}

template <class Backend>
TableUpdateResult SwapTablesOf(Backend& backend, int64_t first_id, int64_t second_id,
                               int64_t first_version, int64_t second_version) {
  return SwapTablesShared(
      first_id, second_id, first_version, second_version,
      [&backend](int64_t table_id, TableInfo& table) {
        return backend.ReadTableById(table_id, table);
      },
      [&backend](int64_t table_id, const std::string& name, int64_t expected_version) {
        return backend.RenameRow(table_id, name, expected_version);
      },
      [&backend, first_id, second_id](auto&& body) {
        RunMetadataTransaction(backend, [&]() {
          std::forward<decltype(body)>(body)();
          const auto tsn = backend.NextCommitTsn();
          for (const auto table_id : {first_id, second_id}) {
            (void)backend.ExecuteWrite("close swapped table version", kObjectVersionCloseTableById,
                                       {ParamNumber(tsn), ParamNumber(table_id)});
          }
          for (const auto table_id : {first_id, second_id}) {
            (void)backend.ExecuteWrite("record swapped table version",
                                       kObjectVersionInsertTableById,
                                       {ParamNumber(tsn), ParamNumber(table_id)});
          }
        });
      });
}

struct PlannedVisibility {
  int64_t table_id = 0;
  int64_t visible_version = 0;
  std::string path;
  std::string memwal_ranges;
  std::string base_publication_kind;
  std::string write_mode;
  int64_t maintenance_cutoff_tsn = 0;
};

}
