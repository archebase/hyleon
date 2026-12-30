#include "hyleon/pgwire/statement_text.hpp"

#include <cstddef>
#include <optional>
#include <string_view>

#include "hyleon/common/text/ascii_case.hpp"

#include "detail/session_helpers.hpp"
#include "detail/session_scan.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

namespace {

bool IsCreateObjectModifier(std::string_view word) {
  return EqualFold(word, "OR") || EqualFold(word, "REPLACE") || EqualFold(word, "UNIQUE") ||
         EqualFold(word, "TEMP") || EqualFold(word, "TEMPORARY") || EqualFold(word, "GLOBAL") ||
         EqualFold(word, "LOCAL") || EqualFold(word, "IF") || EqualFold(word, "NOT") ||
         EqualFold(word, "EXISTS") || EqualFold(word, "MATERIALIZED");
}

bool FillsFromQueryLexeme(const SqlLexeme& lexeme) {
  if (lexeme.kind != SqlLexemeKind::Word) {
    return false;
  }
  return EqualFold(lexeme.text, "SELECT") || EqualFold(lexeme.text, "VALUES") ||
         EqualFold(lexeme.text, "WITH") || EqualFold(lexeme.text, "TABLE");
}

struct ScanState {
  SqlLexeme lexeme;
  size_t pos = 0;
  size_t lexeme_begin = 0;
  size_t spent = 0;
};

SqlLexeme Step(std::string_view sql, ScanState& state, bool& stopped) {
  if (stopped) {
    return SqlLexeme{};
  }
  state.pos = SkipTrivia(sql, state.pos);
  if (state.spent >= StatementText::kLexemeBudget || state.pos >= sql.size()) {
    stopped = true;
    return SqlLexeme{};
  }
  const size_t begin = state.pos;
  const SqlLexeme next = NextLexeme(sql, state.pos);
  state.lexeme_begin = begin;
  if (next.kind != SqlLexemeKind::End) {
    state.spent++;
  }
  state.lexeme = next;
  return next;
}

std::optional<std::string_view> FindWithTarget(std::string_view sql) {
  ScanState state;
  bool stopped = false;
  const SqlLexeme first = Step(sql, state, stopped);
  if (first.kind != SqlLexemeKind::Word || !EqualFold(first.text, "WITH")) {
    return std::nullopt;
  }
  const size_t after_with = state.pos;
  const SqlLexeme recursive = Step(sql, state, stopped);
  state.pos = stopped || !EqualFold(recursive.text, "RECURSIVE") ? after_with : state.pos;
  for (;;) {
    const SqlLexeme name = Step(sql, state, stopped);
    if (stopped ||
        (name.kind != SqlLexemeKind::Word && name.kind != SqlLexemeKind::QuotedIdentifier)) {
      return std::nullopt;
    }
    const SqlLexeme as = Step(sql, state, stopped);
    if (stopped || as.kind != SqlLexemeKind::Word || !EqualFold(as.text, "AS")) {
      return std::nullopt;
    }
    SqlLexeme next = Step(sql, state, stopped);
    if (stopped) {
      return std::nullopt;
    }
    if (next.kind == SqlLexemeKind::Word && EqualFold(next.text, "NOT")) {
      next = Step(sql, state, stopped);
      if (stopped) {
        return std::nullopt;
      }
    }
    if (next.kind == SqlLexemeKind::Word && EqualFold(next.text, "MATERIALIZED")) {
      next = Step(sql, state, stopped);
      if (stopped) {
        return std::nullopt;
      }
    }
    if (!next.IsSymbol('(')) {
      return std::nullopt;
    }
    const size_t open = state.lexeme_begin;
    const size_t close = FindMatchingParen(sql, open);
    if (close == std::string_view::npos) {
      return std::nullopt;
    }
    state.pos = close + 1;
    const SqlLexeme after = Step(sql, state, stopped);
    if (stopped) {
      return std::nullopt;
    }
    if (after.IsSymbol(',')) {
      continue;
    }
    if (after.kind != SqlLexemeKind::Word) {
      return std::nullopt;
    }
    return after.text;
  }
}

bool FillsFromQuery(std::string_view sql) {
  size_t pos = 0;
  NextLexeme(sql, pos);
  for (size_t lexemes = 0; lexemes < StatementText::kLexemeBudget; lexemes++) {
    const SqlLexeme lexeme = NextLexeme(sql, pos);
    if (lexeme.kind == SqlLexemeKind::End) {
      return false;
    }
    if (lexeme.kind != SqlLexemeKind::Word || !EqualFold(lexeme.text, "AS")) {
      continue;
    }
    return FillsFromQueryLexeme(NextLexeme(sql, pos));
  }
  return false;
}

}

StatementText::StatementText(std::string_view sql) : sql_(sql) {
  ReadLeadingWords();
  ReadCreateObject();
  ReadWithTarget();
  ReadTransactionFacts();
}

bool StatementText::FirstIs(std::string_view word) const {
  return EqualFold(first_, word);
}

bool StatementText::SecondIs(std::string_view word) const {
  return EqualFold(second_, word);
}

bool StatementText::CreateObjectIs(std::string_view word) const {
  return EqualFold(create_object_, word);
}

bool StatementText::CreateFillsFromQuery() const {
  return create_fills_from_query_;
}

bool StatementText::CreateReportsQueryTag() const {
  return CreateObjectIs("TABLE") && create_fills_from_query_;
}

bool StatementText::DataModifyingWithCte() const {
  return EqualFold(with_target_, "INSERT") || EqualFold(with_target_, "UPDATE") ||
         EqualFold(with_target_, "DELETE");
}

bool StatementText::IsTransactionBegin() const {
  return FirstIs("BEGIN") || FirstIs("START");
}

bool StatementText::IsTransactionEnd() const {
  if (!(FirstIs("COMMIT") || FirstIs("ROLLBACK") || FirstIs("END") || FirstIs("ABORT"))) {
    return false;
  }
  return !IsRollbackToSavepoint();
}

bool StatementText::IsRollbackToSavepoint() const {
  return FirstIs("ROLLBACK") && SecondIs("TO");
}

bool StatementText::IsRollbackEnd() const {
  return FirstIs("ROLLBACK") || FirstIs("ABORT");
}

bool StatementText::IsTransactionChain() const {
  return transaction_chain_;
}

std::optional<CommandTagKind> StatementText::TransactionControl() const {
  if ((FirstIs("BEGIN") || FirstIs("START")) &&
      (FirstIs("BEGIN") || second_.empty() || SecondIs("TRANSACTION") || SecondIs("WORK"))) {
    return CommandTagKind::Begin;
  }
  if ((FirstIs("ROLLBACK") || FirstIs("ABORT")) && !SecondIs("TO")) {
    return CommandTagKind::Rollback;
  }
  if (FirstIs("COMMIT") || FirstIs("END")) {
    return CommandTagKind::Commit;
  }
  return std::nullopt;
}

bool StatementText::IsServerStatementWithTagOnly() const {
  return (FirstIs("CREATE") && SecondIs("FUNCTION")) || (FirstIs("DROP") && SecondIs("FUNCTION"));
}

bool StatementText::ReturnsNoRows(duckdb::StatementType type) const {
  if (FirstIs("TRUNCATE") || IsServerStatementWithTagOnly()) {
    return true;
  }
  switch (type) {
    case duckdb::StatementType::TRANSACTION_STATEMENT:
    case duckdb::StatementType::CREATE_STATEMENT:
    case duckdb::StatementType::DROP_STATEMENT:
    case duckdb::StatementType::ALTER_STATEMENT:
    case duckdb::StatementType::SET_STATEMENT:
    case duckdb::StatementType::VARIABLE_SET_STATEMENT:
      return true;
    default:
      return false;
  }
}

void StatementText::ReadLeadingWords() {
  size_t pos = 0;
  first_ = NextWord(sql_, pos);
  if (first_.empty()) {
    return;
  }
  for (size_t words = 0; words < kWordBudget; words++) {
    const std::string_view word = NextWord(sql_, pos);
    if (word.empty()) {
      return;
    }
    if (words == 0) {
      second_ = word;
      continue;
    }
    if (third_.empty() && !IsDdlModifier(word)) {
      third_ = word;
      return;
    }
  }
}

void StatementText::ReadCreateObject() {
  if (!FirstIs("CREATE")) {
    return;
  }
  size_t pos = 0;
  NextWord(sql_, pos);
  for (size_t lexemes = 0; lexemes < kLexemeBudget; lexemes++) {
    const SqlLexeme lexeme = NextLexeme(sql_, pos);
    if (lexeme.kind != SqlLexemeKind::Word) {
      return;
    }
    if (IsCreateObjectModifier(lexeme.text)) {
      continue;
    }
    create_object_ = lexeme.text;
    create_fills_from_query_ = FillsFromQuery(sql_);
    return;
  }
}

void StatementText::ReadWithTarget() {
  if (!FirstIs("WITH")) {
    return;
  }
  const std::optional<std::string_view> target = FindWithTarget(sql_);
  with_target_ = target.has_value() ? *target : std::string_view();
}

void StatementText::ReadTransactionFacts() {
  if (!(FirstIs("COMMIT") || FirstIs("ROLLBACK") || FirstIs("END") || FirstIs("ABORT"))) {
    return;
  }
  size_t pos = 0;
  size_t scanned = 0;
  for (size_t words = 0; words < kWordBudget; words++) {
    const std::string_view word = NextWord(sql_, pos);
    if (word.empty()) {
      return;
    }
    scanned += word.size();
    if (scanned > kScanLimit) {
      return;
    }
    if (EqualFold(word, "CHAIN")) {
      transaction_chain_ = true;
      return;
    }
  }
}

}
