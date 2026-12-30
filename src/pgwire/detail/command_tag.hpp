#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "duckdb/common/enums/statement_type.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/statement_text.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

inline std::string RowCountTag(std::string_view verb, duckdb::idx_t rows) {
  return std::string(verb) + " " + std::to_string(rows);
}

inline std::string SelectTag(duckdb::idx_t rows) {
  return RowCountTag("SELECT", rows);
}

inline std::string InsertTag(duckdb::idx_t rows) {
  return RowCountTag("INSERT 0", rows);
}

inline std::string CommandTagOf(CommandTagKind kind, duckdb::idx_t rows) {
  switch (kind) {
    case CommandTagKind::Select:
      return SelectTag(rows);
    case CommandTagKind::Begin:
      return "BEGIN";
    case CommandTagKind::Commit:
      return "COMMIT";
    case CommandTagKind::Rollback:
      return "ROLLBACK";
  }
  return SelectTag(rows);
}

inline std::string SettingTag(std::string_view word) {
  return UnfoldAscii(word);
}

inline std::string StatementCommandTag(const StatementText& text, duckdb::StatementType type,
                                       duckdb::idx_t rows_changed, duckdb::idx_t row_count) {
  if (type == duckdb::StatementType::EXTENSION_STATEMENT) {
    if (text.FirstIs("CREATE") && !text.CreateObject().empty()) {
      return "CREATE " + UnfoldAscii(text.CreateObject());
    }
    if ((text.FirstIs("DROP") || text.FirstIs("ALTER")) && !text.Second().empty()) {
      return UnfoldAscii(text.First()) + " " + UnfoldAscii(text.Second());
    }
  }
  if (text.FirstIs("SHOW")) {
    return "SHOW";
  }
  if (text.FirstIs("SET")) {
    return "SET";
  }
  if (text.FirstIs("RESET")) {
    return "RESET";
  }
  if (text.FirstIs("DISCARD")) {
    return "DISCARD";
  }
  if (text.FirstIs("TRUNCATE")) {
    return "TRUNCATE TABLE";
  }
  if (text.FirstIs("SELECT") || text.FirstIs("VALUES") || text.FirstIs("TABLE")) {
    return SelectTag(row_count);
  }
  if (text.FirstIs("WITH")) {
    const duckdb::idx_t affected = rows_changed > 0 ? rows_changed : row_count;
    if (EqualFold(text.WithTarget(), "INSERT")) {
      return InsertTag(affected);
    }
    if (EqualFold(text.WithTarget(), "UPDATE")) {
      return RowCountTag("UPDATE", affected);
    }
    if (EqualFold(text.WithTarget(), "DELETE")) {
      return RowCountTag("DELETE", affected);
    }
    return SelectTag(row_count);
  }

  switch (type) {
    case duckdb::StatementType::SELECT_STATEMENT:
      return SelectTag(row_count);
    case duckdb::StatementType::INSERT_STATEMENT:
      return InsertTag(rows_changed);
    case duckdb::StatementType::UPDATE_STATEMENT:
      return RowCountTag("UPDATE", rows_changed);
    case duckdb::StatementType::DELETE_STATEMENT:
      return RowCountTag("DELETE", rows_changed);
    case duckdb::StatementType::TRANSACTION_STATEMENT:
      if (const auto control = text.TransactionControl()) {
        return CommandTagOf(*control, 0);
      }
      return UnfoldAscii(text.First());
    case duckdb::StatementType::COPY_STATEMENT:
      return RowCountTag("COPY", rows_changed);
    case duckdb::StatementType::CREATE_STATEMENT:
      if (text.CreateReportsQueryTag()) {
        return SelectTag(rows_changed > 0 ? rows_changed : row_count);
      }
      return "CREATE " + UnfoldAscii(text.CreateObject());
    case duckdb::StatementType::DROP_STATEMENT:
      return "DROP " + UnfoldAscii(text.Second());
    case duckdb::StatementType::ALTER_STATEMENT:
      return "ALTER " + UnfoldAscii(text.Second());
    case duckdb::StatementType::EXPLAIN_STATEMENT:
      return "EXPLAIN";
    case duckdb::StatementType::ANALYZE_STATEMENT:
      return "ANALYZE";
    case duckdb::StatementType::VACUUM_STATEMENT:
      return "VACUUM";
    case duckdb::StatementType::PRAGMA_STATEMENT:
      return "PRAGMA";
    case duckdb::StatementType::CALL_STATEMENT:
      return "CALL";
    case duckdb::StatementType::SET_STATEMENT:
    case duckdb::StatementType::VARIABLE_SET_STATEMENT:
      return "SET";
    default:
      return text.First().empty() ? std::string("OK") : UnfoldAscii(text.First());
  }
}

}
