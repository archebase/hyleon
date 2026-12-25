#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "duckdb/common/enums/statement_type.hpp"

namespace hyleon::pgwire {

enum class CommandTagKind : uint8_t {
  kSelect,
  kBegin,
  kCommit,
  kRollback,
};

class StatementText {
public:
  StatementText() = default;
  explicit StatementText(std::string_view sql);

  static constexpr size_t kScanLimit = 4096;
  static constexpr size_t kLexemeBudget = 64;
  static constexpr size_t kWordBudget = 64;

  [[nodiscard]] std::string_view Text() const {
    return sql_;
  }

  [[nodiscard]] std::string_view First() const {
    return first_;
  }

  [[nodiscard]] std::string_view Second() const {
    return second_;
  }

  [[nodiscard]] std::string_view Third() const {
    return third_;
  }

  [[nodiscard]] std::string_view CreateObject() const {
    return create_object_;
  }

  [[nodiscard]] std::string_view WithTarget() const {
    return with_target_;
  }

  [[nodiscard]] bool FirstIs(std::string_view word) const;
  [[nodiscard]] bool SecondIs(std::string_view word) const;
  [[nodiscard]] bool CreateObjectIs(std::string_view word) const;
  [[nodiscard]] bool CreateFillsFromQuery() const;
  [[nodiscard]] bool CreateReportsQueryTag() const;
  [[nodiscard]] bool DataModifyingWithCte() const;
  [[nodiscard]] bool IsTransactionBegin() const;
  [[nodiscard]] bool IsTransactionEnd() const;
  [[nodiscard]] bool IsRollbackToSavepoint() const;
  [[nodiscard]] bool IsRollbackEnd() const;
  [[nodiscard]] bool IsTransactionChain() const;
  [[nodiscard]] bool IsServerStatementWithTagOnly() const;
  [[nodiscard]] std::optional<CommandTagKind> TransactionControl() const;

  [[nodiscard]] bool ReturnsNoRows(duckdb::StatementType type) const;

private:
  void ReadLeadingWords();
  void ReadCreateObject();
  void ReadWithTarget();
  void ReadTransactionFacts();

  std::string_view sql_;
  std::string_view first_;
  std::string_view second_;
  std::string_view third_;
  std::string_view create_object_;
  std::string_view with_target_;
  bool create_fills_from_query_ = false;
  bool transaction_chain_ = false;
};

}
