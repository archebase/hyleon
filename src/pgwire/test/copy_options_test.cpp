#include <signal.h>
#include <sys/resource.h>
#include <csignal>

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/transaction_failure.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/types.hpp"

#include "duckdb.hpp"

#include <unistd.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "catch.hpp"
#include "copy_test_support.hpp"
#include "pgwire_test_support.hpp"
using namespace ::hyleon::common::failure;
using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::BinaryCopyRecords;
using ::hyleon::testing::CopyInSession;
using ::hyleon::testing::CopyInto;
using ::hyleon::testing::DirectoryEntries;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::StartSession;
using ::hyleon::testing::TwoColumns;

using ::hyleon::pgwire::CopyError;
using ::hyleon::pgwire::CopyParseOutcome;
using ::hyleon::pgwire::CopyRequest;
using ::hyleon::pgwire::CopyTargetColumn;
using ::hyleon::pgwire::ParseCopyStatement;

CopyRequest Parsed(const std::string& sql) {
  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Accepted));
  REQUIRE(error.message.empty());
  return statement;
}

void Rejected(const std::string& sql) {
  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Rejected));
  REQUIRE((error.sqlstate == "22023"));
}

void RejectedConflict(const std::string& sql) {
  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Rejected));
  REQUIRE((error.sqlstate == std::string(::hyleon::common::failure::sqlstate::kSyntaxError)));
  REQUIRE((error.message == "conflicting or redundant options"));
}

void RejectedLineBreakDelimiter(const std::string& sql) {
  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Rejected));
  REQUIRE(
      (error.sqlstate == std::string(::hyleon::common::failure::sqlstate::kInvalidParameterValue)));
  REQUIRE((error.message.find("cannot be newline or carriage return") != std::string::npos));
}

void RejectedLineBreakQuoteOrEscape(const std::string& sql, const std::string& expected_message) {
  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Rejected));
  REQUIRE(
      (error.sqlstate == std::string(::hyleon::common::failure::sqlstate::kInvalidParameterValue)));
  REQUIRE((error.message == expected_message));
}

::hyleon::testing::OwnTempDirectoryDeployment OwnTempCopyDeployment(const std::string& name) {
  return ::hyleon::testing::OwnTempDirectoryDeployment(name);
}

std::unique_ptr<::hyleon::pgwire::Session> StartCopySession(
    const duckdb::shared_ptr<duckdb::DuckDB>& database,
    const std::string& name = "hyleon_copy_failure_test") {
  RecordingSink started;
  return StartSession(database, SessionOptionsFor("hyleon", "hyleon"), name, started);
}

struct TextCopyRoundTrip {
  std::string options;
  std::string value_sql;
  std::string expected_bytes;
};

std::optional<std::string> RoundTripTextCopy(::hyleon::pgwire::Session& session,
                                             const TextCopyRoundTrip& test_case) {
  RecordingSink exported;
  session.SimpleQuery(
      "COPY (SELECT " + test_case.value_sql + " AS a) TO STDOUT (" + test_case.options + ")",
      exported);
  const std::string payload = exported.CopyData();
  REQUIRE((payload == test_case.expected_bytes));

  RecordingSink cleared;
  session.SimpleQuery("DELETE FROM hyleon.main.text_null_round_trip", cleared);
  REQUIRE(cleared.ErrorSqlState().empty());

  RecordingSink copy_in_start;
  REQUIRE((session.TryStartCopyIn(
               "COPY hyleon.main.text_null_round_trip FROM STDIN (" + test_case.options + ")",
               false, copy_in_start) == ::hyleon::pgwire::Session::CopyOutcome::Handled));
  session.AppendCopyData(payload);
  RecordingSink copy_in_done;
  session.FinishCopyIn(copy_in_done);
  REQUIRE(copy_in_done.ErrorSqlState().empty());

  RecordingSink selected;
  session.SimpleQuery("SELECT a FROM hyleon.main.text_null_round_trip", selected);
  const std::vector<std::optional<std::string>> values = selected.FirstColumnValues();
  REQUIRE((values.size() == 1));
  return values[0];
}

class FileSizeLimit {
public:
  explicit FileSizeLimit(rlim_t bytes) : previous_handler_(std::signal(SIGXFSZ, SIG_IGN)) {
    if (::getrlimit(RLIMIT_FSIZE, &previous_limit_) != 0) {
      return;
    }
    rlimit limited = previous_limit_;
    limited.rlim_cur = bytes;
    active_ = ::setrlimit(RLIMIT_FSIZE, &limited) == 0;
  }

  ~FileSizeLimit() {
    if (active_) {
      ::setrlimit(RLIMIT_FSIZE, &previous_limit_);
    }
    if (std::signal(SIGXFSZ, previous_handler_) == SIG_ERR) {
      std::cerr << "could not restore the SIGXFSZ handler\n";
    }
  }

  FileSizeLimit(const FileSizeLimit&) = delete;
  FileSizeLimit& operator=(const FileSizeLimit&) = delete;
  FileSizeLimit(FileSizeLimit&&) = delete;
  FileSizeLimit& operator=(FileSizeLimit&&) = delete;

  [[nodiscard]] bool Active() const {
    return active_;
  }

private:
  rlimit previous_limit_{};
  void (*previous_handler_)(int) = SIG_DFL;
  bool active_ = false;
};

std::unique_ptr<::hyleon::pgwire::Session> StartPendingBatchSession(
    const duckdb::shared_ptr<duckdb::DuckDB>& database, const std::string& target_columns) {
  std::unique_ptr<::hyleon::pgwire::Session> session = StartCopySession(database);
  if (session == nullptr) {
    return nullptr;
  }
  RecordingSink created;
  session->SimpleQuery(
      "CREATE TABLE copy_target(" + target_columns + "); CREATE TABLE audit_log(note VARCHAR)",
      created);
  if (!created.ErrorSqlState().empty()) {
    return nullptr;
  }
  return session;
}

void ExpectPendingStatementsSkipped(const std::unique_ptr<::hyleon::pgwire::Session>& session,
                                    const RecordingSink& failed) {
  REQUIRE((failed.MessageCount('E') == 1));
  REQUIRE((failed.MessageCount('C') == 0));
  REQUIRE((failed.MessageCount('Z') == 1));
  REQUIRE((!session->CopyInPending()));

  RecordingSink audit;
  session->SimpleQuery("SELECT note FROM audit_log", audit);
  REQUIRE(audit.FirstColumnValues().empty());
}

}

TEST_CASE("COPY TO options a CSV NULL string", "[pgwire_copy_options]") {
  const CopyRequest statement =
      Parsed("COPY (SELECT NULL::VARCHAR AS a) TO STDOUT (FORMAT csv, NULL 'NA')");
  REQUIRE((statement.direction == CopyDirection::ToStdout));
  REQUIRE((statement.options.format == CopyOptions::Format::Csv));
  REQUIRE((statement.options.null_string == "NA"));

  const CopyRequest quoted = Parsed("COPY t TO STDOUT (FORMAT csv, NULL 'a\tb')");
  REQUIRE((quoted.options.null_string == "a\tb"));
}

TEST_CASE("COPY TO format defaults", "[pgwire_copy_options]") {
  const CopyRequest csv = Parsed("COPY (SELECT 1) TO STDOUT (FORMAT csv)");
  REQUIRE((csv.options.delimiter == ','));
  REQUIRE((csv.options.quote == '"'));
  REQUIRE((csv.options.escape == '"'));
  REQUIRE(csv.options.null_string.empty());

  const CopyRequest text = Parsed("COPY (SELECT 1) TO STDOUT");
  REQUIRE((text.options.delimiter == '\t'));
  REQUIRE((text.options.null_string == "\\N"));
}

TEST_CASE("COPY TO conflicting format options", "[pgwire_copy_options]") {
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, DELIMITER ',', QUOTE ',')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, NULL 'a,b')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, DELIMITER ';', NULL 'a;b')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, NULL 'a\"b')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, NULL 'a\nb')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT csv, NULL 'a\rb')");
  Rejected("COPY (SELECT 1) TO STDOUT (FORMAT text, NULL 'a\tb')");
}

TEST_CASE("a COPY format option is named once whatever spelling the options use",
          "[pgwire_copy_options]") {
  for (const char* const options :
       {"CSV, FORMAT csv", "FORMAT csv, CSV", "FORMAT csv, BINARY", "BINARY, FORMAT csv",
        "FORMAT text, CSV", "FORMAT csv, FORMAT text", "CSV, BINARY"}) {
    INFO("options: " << options);
    RejectedConflict(std::string("COPY (SELECT 1) TO STDOUT (") + options + ")");
    RejectedConflict(std::string("COPY t FROM STDIN (") + options + ")");
  }
  const CopyRequest csv = Parsed("COPY (SELECT 1) TO STDOUT (CSV)");
  REQUIRE((csv.options.format == CopyOptions::Format::Csv));
  const CopyRequest binary = Parsed("COPY (SELECT 1) TO STDOUT (BINARY)");
  REQUIRE((binary.options.format == CopyOptions::Format::Binary));
}

TEST_CASE("a COPY header option reads every boolean spelling", "[pgwire_copy_options]") {
  for (const char* const spelling : {"true", "on", "yes", "1", "t", "TRUE", "Yes", "ON"}) {
    INFO("spelling: " << spelling);
    const CopyRequest statement =
        Parsed(std::string("COPY t FROM STDIN (FORMAT csv, HEADER ") + spelling + ")");
    REQUIRE(statement.options.header);
  }
  for (const char* const spelling : {"false", "off", "no", "0", "f", "FALSE", "No", "OFF"}) {
    INFO("spelling: " << spelling);
    const CopyRequest statement =
        Parsed(std::string("COPY t FROM STDIN (FORMAT csv, HEADER ") + spelling + ")");
    REQUIRE(!statement.options.header);
  }
}

TEST_CASE("a COPY header option rejects a value outside the boolean spellings",
          "[pgwire_copy_options]") {
  for (const char* const spelling : {"abc", "maybe", "2", "truex", "''", "'yes please'"}) {
    INFO("spelling: " << spelling);
    CopyRequest statement;
    CopyError error;
    const std::string sql = std::string("COPY t FROM STDIN (FORMAT csv, HEADER ") + spelling + ")";
    REQUIRE((ParseCopyStatement(sql, statement, error) == CopyParseOutcome::Rejected));
    REQUIRE((error.sqlstate ==
             std::string(::hyleon::common::failure::sqlstate::kInvalidParameterValue)));
    REQUIRE((error.message.find("COPY header requires a Boolean value") != std::string::npos));
  }
  const CopyRequest without_value = Parsed("COPY t FROM STDIN (FORMAT csv, HEADER)");
  REQUIRE(without_value.options.header);
}

TEST_CASE("a line break delimiter is rejected and HEADER follows the format",
          "[pgwire_copy_options]") {
  const CopyRequest text_header = Parsed("COPY t FROM STDIN (FORMAT text, HEADER)");
  REQUIRE(text_header.options.header);
  const CopyRequest text_header_false = Parsed("COPY t FROM STDIN (HEADER false)");
  REQUIRE(!text_header_false.options.header);

  const CopyRequest csv = Parsed("COPY t FROM STDIN (FORMAT csv, HEADER)");
  REQUIRE(csv.options.header);

  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT text, DELIMITER E'\\n')");
  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT text, DELIMITER E'\\r')");
  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\n')");
  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\r')");
  RejectedLineBreakDelimiter("COPY t TO STDOUT (DELIMITER E'\\n')");
  RejectedLineBreakDelimiter("COPY t FROM STDIN WITH DELIMITER E'\\n'");
  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT text, DELIMITER '\n')");
  RejectedLineBreakDelimiter("COPY t FROM STDIN (FORMAT csv, DELIMITER '\r')");

  const CopyRequest semicolon = Parsed("COPY t FROM STDIN (FORMAT csv, DELIMITER ';')");
  REQUIRE((semicolon.options.delimiter == ';'));

  const CopyRequest escaped_tab = Parsed("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\t')");
  REQUIRE((escaped_tab.options.delimiter == '\t'));
}

TEST_CASE("a line break COPY quote or escape is rejected", "[pgwire_copy_options]") {
  const std::string quote_message = "COPY quote must not be a newline or carriage return";
  const std::string escape_message = "COPY escape must not be a newline or carriage return";

  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, QUOTE E'\\n')", quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, QUOTE E'\\r')", quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t TO STDOUT (FORMAT csv, QUOTE E'\\n')", quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN WITH (FORMAT csv, QUOTE E'\\n')",
                                 quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN CSV QUOTE E'\\n'", quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, QUOTE '\n')", quote_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, QUOTE '\r')", quote_message);

  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, ESCAPE E'\\n')", escape_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, ESCAPE E'\\r')", escape_message);
  RejectedLineBreakQuoteOrEscape("COPY t TO STDOUT (FORMAT csv, ESCAPE E'\\n')", escape_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN CSV ESCAPE E'\\r'", escape_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, ESCAPE '\n')", escape_message);
  RejectedLineBreakQuoteOrEscape("COPY t FROM STDIN (FORMAT csv, ESCAPE '\r')", escape_message);
}

TEST_CASE("COPY TO parenthesized query scanning", "[pgwire_copy_options]") {
  const CopyRequest extended = Parsed("COPY (SELECT E'it\\'s') TO STDOUT");
  REQUIRE(extended.source_is_query);
  REQUIRE((extended.source == "(SELECT E'it\\'s')"));

  const CopyRequest file =
      Parsed("COPY (SELECT E'it\\'s') TO '/tmp/hyleon_copy_options_test.bin' (FORMAT binary)");
  REQUIRE((file.direction == CopyDirection::ToFile));
  REQUIRE((file.path == "/tmp/hyleon_copy_options_test.bin"));

  CopyRequest delegated;
  CopyError delegated_error;
  REQUIRE((ParseCopyStatement("COPY (SELECT E'it\\'s') TO '/tmp/hyleon_copy_options_test.csv'",
                              delegated, delegated_error) == CopyParseOutcome::NotCopy));

  const CopyRequest standard = Parsed("COPY (SELECT 'C:\\temp') TO STDOUT");
  REQUIRE((standard.source == "(SELECT 'C:\\temp')"));

  const CopyRequest trailing = Parsed("COPY (SELECT 'a\\') TO STDOUT");
  REQUIRE((trailing.source == "(SELECT 'a\\')"));
}

TEST_CASE("COPY TO CSV output", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-copy-to-csv");
  const auto& database = deployment.database;
  const auto session = StartCopySession(database, "hyleon_copy_options_test");
  REQUIRE((session != nullptr));

  RecordingSink null_value;
  session->SimpleQuery("COPY (SELECT NULL::VARCHAR AS a) TO STDOUT (FORMAT csv, NULL 'NA')",
                       null_value);
  REQUIRE((null_value.CopyData() == "NA\n"));

  RecordingSink null_text;
  session->SimpleQuery("COPY (SELECT 'NA'::VARCHAR AS a) TO STDOUT (FORMAT csv, NULL 'NA')",
                       null_text);
  REQUIRE((null_text.CopyData() == "\"NA\"\n"));

  RecordingSink default_null;
  session->SimpleQuery("COPY (SELECT NULL::VARCHAR AS a) TO STDOUT (FORMAT csv)", default_null);
  REQUIRE((default_null.CopyData() == "\n"));

  RecordingSink empty_text;
  session->SimpleQuery("COPY (SELECT ''::VARCHAR AS a) TO STDOUT (FORMAT csv)", empty_text);
  REQUIRE((empty_text.CopyData() == "\"\"\n"));

  RecordingSink extended;
  session->SimpleQuery("COPY (SELECT E'it\\'s'::VARCHAR AS a) TO STDOUT (FORMAT csv)", extended);
  REQUIRE((extended.CopyData() == "it's\n"));
}

namespace {

std::filesystem::path PrepareLegacyCopyDirectory() {
  const std::filesystem::path directory = std::filesystem::temp_directory_path() /
                                          ("hyleon_copy_legacy_file_" + std::to_string(::getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  return directory;
}

void WriteLegacyCopySource(const std::filesystem::path& source) {
  const std::string contents = "id,note\n1,one\n2,\n";
  std::ofstream file(source, std::ios::binary | std::ios::trunc);
  REQUIRE(file.good());
  file << contents;
  REQUIRE(file.good());
}

void VerifyLegacyCopyImportedRows(::hyleon::pgwire::Session& session) {
  RecordingSink selected;
  session.SimpleQuery("SELECT b FROM legacy_copy ORDER BY a", selected);
  REQUIRE((selected.FirstColumnValues() ==
           std::vector<std::optional<std::string>>{"one", std::nullopt, "note"}));
}

void ClearLegacyCopyTable(::hyleon::pgwire::Session& session) {
  RecordingSink cleared;
  session.SimpleQuery("DELETE FROM legacy_copy", cleared);
  REQUIRE(cleared.ErrorSqlState().empty());
}

void VerifyLegacyCopyExportedFile(const std::filesystem::path& target) {
  std::ifstream written_file(target, std::ios::binary);
  REQUIRE(written_file.good());
  std::vector<std::string> written;
  std::string line;
  while (std::getline(written_file, line)) {
    written.push_back(line);
  }
  std::sort(written.begin(), written.end());
  REQUIRE((written == std::vector<std::string>{"1,one", "2,", "id,note"}));
}

}

TEST_CASE("COPY FROM and COPY TO with legacy file options", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-legacy-options");
  const auto& database = deployment.database;
  const auto session = StartCopySession(database, "hyleon_copy_legacy_file_test");
  REQUIRE((session != nullptr));

  RecordingSink created;
  session->SimpleQuery("CREATE TABLE legacy_copy(a VARCHAR, b VARCHAR)", created);
  REQUIRE(created.ErrorSqlState().empty());

  const std::filesystem::path directory = PrepareLegacyCopyDirectory();
  const std::filesystem::path source = directory / "rows.csv";
  WriteLegacyCopySource(source);

  RecordingSink copied;
  session->SimpleQuery("COPY legacy_copy FROM '" + source.string() + "' CSV NULL ''", copied);
  REQUIRE(copied.ErrorSqlState().empty());

  VerifyLegacyCopyImportedRows(*session);

  ClearLegacyCopyTable(*session);

  RecordingSink encoded;
  session->SimpleQuery(
      "COPY legacy_copy FROM '" + source.string() + "' CSV NULL '' ENCODING 'utf-8'", encoded);
  REQUIRE(encoded.ErrorSqlState().empty());

  RecordingSink recounted;
  session->SimpleQuery("SELECT b FROM legacy_copy ORDER BY a", recounted);
  REQUIRE((recounted.FirstColumnValues() ==
           std::vector<std::optional<std::string>>{"one", std::nullopt, "note"}));

  const std::filesystem::path target = directory / "out.csv";
  RecordingSink exported;
  session->SimpleQuery("COPY legacy_copy TO '" + target.string() + "' CSV NULL ''", exported);
  REQUIRE(exported.ErrorSqlState().empty());

  VerifyLegacyCopyExportedFile(target);

  std::filesystem::remove_all(directory);
}

TEST_CASE("COPY TO CSV output escaping", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-copy-to-csv-escaping");
  const auto& database = deployment.database;
  const auto session = StartCopySession(database, "hyleon_copy_escape_test");
  REQUIRE((session != nullptr));

  const CopyRequest custom = Parsed("COPY (SELECT 1) TO STDOUT (FORMAT csv, ESCAPE '!')");
  REQUIRE(custom.options.has_escape);
  REQUIRE((custom.options.escape == '!'));

  RecordingSink default_escape;
  session->SimpleQuery("COPY (SELECT 'a\"b'::VARCHAR AS a) TO STDOUT (FORMAT csv)", default_escape);
  REQUIRE((default_escape.CopyData() == "\"a\"\"b\"\n"));

  RecordingSink explicit_escape;
  session->SimpleQuery("COPY (SELECT 'a\"b'::VARCHAR AS a) TO STDOUT (FORMAT csv, ESCAPE '\\')",
                       explicit_escape);
  REQUIRE((explicit_escape.CopyData() == "\"a\\\"b\"\n"));

  RecordingSink escaped_escape;
  session->SimpleQuery(
      "COPY (SELECT 'a' || chr(92) || ',b' AS a) TO STDOUT (FORMAT csv, ESCAPE '\\')",
      escaped_escape);
  REQUIRE((escaped_escape.CopyData() == "\"a\\\\,b\"\n"));

  RecordingSink created;
  session->SimpleQuery("CREATE TABLE hyleon.main.csv_escape_round_trip(a VARCHAR)", created);

  RecordingSink exported;
  session->SimpleQuery(
      "COPY (SELECT 'a' || chr(92) || chr(34) || 'b' AS a) TO STDOUT (FORMAT csv, ESCAPE '\\')",
      exported);
  const std::string payload = exported.CopyData();
  REQUIRE((payload == "\"a\\\\\\\"b\"\n"));

  RecordingSink copy_in_start;
  REQUIRE((session->TryStartCopyIn(
               "COPY hyleon.main.csv_escape_round_trip FROM STDIN (FORMAT csv, ESCAPE '\\')", false,
               copy_in_start) == ::hyleon::pgwire::Session::CopyOutcome::Handled));
  session->AppendCopyData(payload);
  RecordingSink copy_in_done;
  session->FinishCopyIn(copy_in_done);

  RecordingSink selected;
  session->SimpleQuery("SELECT a FROM hyleon.main.csv_escape_round_trip", selected);
  const std::vector<std::optional<std::string>> values = selected.FirstColumnValues();
  REQUIRE((values.size() == 1));
  REQUIRE((values[0] == std::optional<std::string>("a\\\"b")));
}

TEST_CASE("COPY TO text output that collides with the NULL string", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-text-null");
  const auto& database = deployment.database;
  const auto session = StartCopySession(database, "hyleon_copy_text_null_test");
  REQUIRE((session != nullptr));

  RecordingSink created;
  session->SimpleQuery("CREATE TABLE hyleon.main.text_null_round_trip(a VARCHAR)", created);
  REQUIRE(created.ErrorSqlState().empty());

  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL 'NA'", "'NA'", "\\x4eA\n"}) ==
           std::optional<std::string>("NA")));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL 'NA'", "'NAA'", "NAA\n"}) ==
           std::optional<std::string>("NAA")));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL 'NA'", "'xNA'", "xNA\n"}) ==
           std::optional<std::string>("xNA")));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL 'NA'", "NULL::VARCHAR", "NA\n"}) ==
           std::nullopt));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL ''", "'NA'", "NA\n"}) ==
           std::optional<std::string>("NA")));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text, NULL ''", "'a b'", "a b\n"}) ==
           std::optional<std::string>("a b")));
  REQUIRE((RoundTripTextCopy(*session, {"FORMAT text", "'\\N'", "\\\\N\n"}) ==
           std::optional<std::string>("\\N")));

  RecordingSink columns;
  session->SimpleQuery(
      "COPY (SELECT 'NA'::VARCHAR AS a, 'NA'::VARCHAR AS b) TO STDOUT (FORMAT text, NULL 'NA')",
      columns);
  REQUIRE((columns.CopyData() == "\\x4eA\t\\x4eA\n"));

  RecordingSink header;
  session->SimpleQuery(
      "COPY (SELECT 'NA'::VARCHAR AS \"NA\") TO STDOUT (FORMAT text, NULL 'NA', HEADER)", header);
  REQUIRE((header.CopyData() == "\\x4eA\n\\x4eA\n"));
}

TEST_CASE("a COPY file read error is reported as an IO error", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-file-read-error");
  const auto& database = deployment.database;
  const auto session = StartCopySession(database);
  REQUIRE((session != nullptr));

  RecordingSink created;
  session->SimpleQuery("CREATE TABLE copy_target(a VARCHAR)", created);
  REQUIRE(created.ErrorSqlState().empty());

  const std::filesystem::path directory = std::filesystem::temp_directory_path() /
                                          ("hyleon_copy_read_error_" + std::to_string(::getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const std::string path = "'" + directory.string() + "'";

  RecordingSink text_copy;
  session->SimpleQuery("COPY copy_target FROM " + path, text_copy);
  REQUIRE((text_copy.ErrorSqlState() == "58030"));
  REQUIRE((text_copy.MessageCount('C') == 0));

  RecordingSink binary_copy;
  session->SimpleQuery("COPY copy_target FROM " + path + " (FORMAT binary)", binary_copy);
  REQUIRE((binary_copy.ErrorSqlState() == "58030"));
  REQUIRE((binary_copy.MessageCount('C') == 0));

  std::filesystem::remove_all(directory);
}

TEST_CASE("a CopyFail discards the statements that follow the COPY", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-copyfail-follows-1");
  const auto& database = deployment.database;
  const auto session = StartPendingBatchSession(database, "a VARCHAR");
  REQUIRE((session != nullptr));

  RecordingSink failed;
  session->SimpleQuery("COPY copy_target FROM STDIN; INSERT INTO audit_log VALUES ('copied')",
                       failed);
  REQUIRE((session->CopyInPending()));
  session->FailCopyIn("boom", failed);
  REQUIRE((failed.ErrorSqlState() == "57014"));
  ExpectPendingStatementsSkipped(session, failed);
}

TEST_CASE("a COPY data write failure discards the statements that follow the COPY",
          "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-copyfail-follows-2");
  const auto& database = deployment.database;
  const auto session = StartPendingBatchSession(database, "a VARCHAR");
  REQUIRE((session != nullptr));

  RecordingSink failed;
  session->SimpleQuery("COPY copy_target FROM STDIN; INSERT INTO audit_log VALUES ('copied')",
                       failed);
  REQUIRE((session->CopyInPending()));

  const std::string chunk(static_cast<std::size_t>(64) * 1024, 'x');
  {
    const FileSizeLimit limit(static_cast<rlim_t>(1024));
    REQUIRE(limit.Active());
    REQUIRE((!session->AppendCopyData(chunk)));
  }
  REQUIRE((session->CopyInFailed()));

  session->ReportCopyInFailure(failed);
  REQUIRE((failed.ErrorSqlState() == "58030"));
  session->FinishCopyIn(failed);
  ExpectPendingStatementsSkipped(session, failed);
}

TEST_CASE("a COPY load failure discards the statements that follow the COPY",
          "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-copyfail-follows-3");
  const auto& database = deployment.database;
  const auto session = StartPendingBatchSession(database, "a INTEGER");
  REQUIRE((session != nullptr));

  RecordingSink failed;
  session->SimpleQuery("COPY copy_target FROM STDIN; INSERT INTO audit_log VALUES ('copied')",
                       failed);
  REQUIRE((session->CopyInPending()));
  REQUIRE((session->AppendCopyData("not_an_integer\n")));
  session->FinishCopyIn(failed);
  REQUIRE(!failed.ErrorSqlState().empty());
  ExpectPendingStatementsSkipped(session, failed);
}

TEST_CASE("a successful COPY runs the statements that follow it", "[pgwire_copy_options]") {
  const auto deployment = OwnTempCopyDeployment("hyleon-successful-follows");
  const auto& database = deployment.database;
  const auto session = StartPendingBatchSession(database, "a VARCHAR");
  REQUIRE((session != nullptr));

  RecordingSink succeeded;
  session->SimpleQuery("COPY copy_target FROM STDIN; INSERT INTO audit_log VALUES ('copied')",
                       succeeded);
  REQUIRE((session->CopyInPending()));
  REQUIRE((session->AppendCopyData("copied row\n")));
  session->FinishCopyIn(succeeded);
  REQUIRE(succeeded.ErrorSqlState().empty());
  REQUIRE((succeeded.MessageCount('C') == 2));
  REQUIRE((succeeded.MessageCount('Z') == 1));

  RecordingSink audit;
  session->SimpleQuery("SELECT note FROM audit_log", audit);
  REQUIRE((audit.FirstColumnValues() == std::vector<std::optional<std::string>>{"copied"}));

  RecordingSink target;
  session->SimpleQuery("SELECT a FROM copy_target", target);
  REQUIRE((target.FirstColumnValues() == std::vector<std::optional<std::string>>{"copied row"}));
}

TEST_CASE("a binary COPY creates its intermediate files in the given temp directory",
          "[pgwire_copy_options]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-binary-temp-directory";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    CopyInSession session(
        CopyInto("t", CopyOptions::Format::Binary), TwoColumns(),
        "CREATE TABLE t (a INTEGER, b VARCHAR)",
        ::hyleon::pgwire::CopyTempFiles{directory.string(), "hyleon-copy-binary"});
    const std::vector<std::filesystem::path> files = DirectoryEntries(directory);
    REQUIRE((files.size() == 2));
    REQUIRE((files[0].filename() == "hyleon-copy-binary.copy"));
    REQUIRE((files[1].filename() == "hyleon-copy-binary.csv"));
    const std::filesystem::perms owner =
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    const std::filesystem::perms shared =
        std::filesystem::perms::group_all | std::filesystem::perms::others_all;
    for (const auto& file : files) {
      const std::filesystem::perms permissions = std::filesystem::status(file).permissions();
      REQUIRE(((permissions & owner) == owner));
      REQUIRE(((permissions & shared) == std::filesystem::perms::none));
    }
    session.Write(BinaryCopyRecords(2, 0, 0));
    session.Load(2);
  }
  REQUIRE(DirectoryEntries(directory).empty());
  std::filesystem::remove_all(directory);
}

TEST_CASE("a binary COPY keeps no rows when a later batch fails to insert",
          "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("u", CopyOptions::Format::Binary), TwoColumns(),
                        "CREATE TABLE u (a INTEGER PRIMARY KEY, b VARCHAR)");
  session.Write(BinaryCopyRecords(300, 0, 300));
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kUniqueViolation)));
  REQUIRE(!session.Error().message.empty());
  auto counted = session.Query("SELECT count(*) FROM u");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

namespace {

void VerifyLoadedRowsAfterBatches(CopyInSession& session, std::size_t rows) {
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == static_cast<int64_t>(rows)));
}

void VerifyRowsOutsideBatchBoundaries(CopyInSession& session, std::size_t rows) {
  auto first = session.Query("SELECT a, b FROM t WHERE a = 1");
  REQUIRE((first->RowCount() == 1));
  REQUIRE((first->Collection().GetValue(1, 0).ToString() == "row1"));
  auto last = session.Query("SELECT a, b FROM t WHERE a = " + std::to_string(rows));
  REQUIRE((last->RowCount() == 1));
  REQUIRE((last->Collection().GetValue(0, 0).GetValue<int32_t>() == static_cast<int32_t>(rows)));
  REQUIRE((last->Collection().GetValue(1, 0).ToString() == "row" + std::to_string(rows)));
}

}

TEST_CASE("a binary COPY loads every row across each batch boundary", "[pgwire_copy_options]") {
  for (const std::size_t rows :
       {std::size_t{255}, std::size_t{256}, std::size_t{512}, std::size_t{768}}) {
    INFO(rows);
    CopyInSession session(CopyInto("t", CopyOptions::Format::Binary));
    session.Write(BinaryCopyRecords(rows, 0));
    session.Load(rows);
    VerifyLoadedRowsAfterBatches(session, rows);
    VerifyRowsOutsideBatchBoundaries(session, rows);
  }
}

TEST_CASE("a binary COPY keeps no rows when a row before the first batch boundary fails",
          "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary));
  session.Write(BinaryCopyRecords(10, 5));
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kBadCopyFileFormat)));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY joins a caller transaction without committing it",
          "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary));
  REQUIRE((!session.Connection().Query("BEGIN TRANSACTION")->HasError()));
  session.Write(BinaryCopyRecords(300, 0));
  session.Load(300);
  REQUIRE((session.Connection().context->HasActiveTransaction()));
  REQUIRE((!session.Connection().Query("ROLLBACK")->HasError()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY keeps no rows when a timestamp is outside the range",
          "[pgwire_copy_options]") {
  CopyTargetColumn timestamp;
  timestamp.name = "ts";
  timestamp.type = duckdb::LogicalType::TIMESTAMP;
  timestamp.type_oid = ::hyleon::pgwire::pg_oid::kTimestamp;

  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), {timestamp},
                        "CREATE TABLE t (ts TIMESTAMP)");

  std::string data(::hyleon::pgwire::kCopyBinarySignature);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendCopyBinaryRowHeader(data, 1);
  ::hyleon::pgwire::AppendBigEndian32(data, static_cast<uint32_t>(sizeof(int64_t)));
  ::hyleon::pgwire::AppendBigEndian64(
      data, static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - 1));
  ::hyleon::pgwire::AppendBigEndian16(data, 0xFFFF);

  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kDatetimeFieldOverflow)));
  REQUIRE(!session.Error().message.empty());
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY rejects a field larger than the maximum size", "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), TwoColumns());

  std::string data(::hyleon::pgwire::kCopyBinarySignature);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendCopyBinaryRowHeader(data, 2);
  ::hyleon::pgwire::AppendBigEndian32(
      data, static_cast<uint32_t>(::hyleon::pgwire::kCopyMaxDataSize + 1));

  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "COPY field exceeds the maximum size of 1073741824 bytes"));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY rejects a header extension larger than the maximum size",
          "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), TwoColumns());

  std::string data(::hyleon::pgwire::kCopyBinarySignature);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendBigEndian32(
      data, static_cast<uint32_t>(::hyleon::pgwire::kCopyMaxDataSize + 1));

  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kBadCopyFileFormat)));
  REQUIRE((session.Error().message ==
           "COPY file header extension exceeds the maximum size of 1073741824 bytes"));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY rejects data that follows the EOF marker", "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), TwoColumns());

  std::string data = BinaryCopyRecords(2, 0, 0);
  data += "trailing";
  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "received copy data after EOF marker"));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));

  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY reports a short read as a truncated COPY", "[pgwire_copy_options]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), TwoColumns());

  std::string data = BinaryCopyRecords(1, 0, 0);
  data.resize(data.size() - 3);
  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "unexpected EOF in COPY data"));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
}

TEST_CASE("a binary COPY reports a failed read as an IO error", "[pgwire_copy_options]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-binary-read-failure";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);

  CopyInSession session(
      CopyInto("t", CopyOptions::Format::Binary), TwoColumns(),
      "CREATE TABLE t (a INTEGER, b VARCHAR)",
      ::hyleon::pgwire::CopyTempFiles{directory.string(), "hyleon-copy-binary-read"});
  session.Write(BinaryCopyRecords(1, 0, 0));

  const std::filesystem::path raw = directory / "hyleon-copy-binary-read.copy";
  REQUIRE(std::filesystem::is_regular_file(raw));
  REQUIRE(std::filesystem::remove(raw));
  REQUIRE(std::filesystem::create_directory(raw));

  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::failure::sqlstate::kIoError)));
  REQUIRE((session.Error().message == "could not read the COPY data"));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));

  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));

  std::filesystem::remove_all(directory);
}

TEST_CASE("a binary COPY rolls back when the insert path throws", "[pgwire_copy_options]") {
  CopyTargetColumn column;
  column.name = "a";
  column.type = duckdb::LogicalType::LIST(duckdb::LogicalType::INTEGER);
  column.type_oid = ::hyleon::pgwire::ArrayOidFor(::hyleon::pgwire::pg_oid::kText);

  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), {column},
                        "CREATE TABLE t (a INTEGER)");

  const std::string element("abc");
  std::string array;
  ::hyleon::pgwire::AppendBigEndian32(array, 1);
  ::hyleon::pgwire::AppendBigEndian32(array, 0);
  ::hyleon::pgwire::AppendBigEndian32(array, ::hyleon::pgwire::pg_oid::kText);
  ::hyleon::pgwire::AppendBigEndian32(array, 1);
  ::hyleon::pgwire::AppendBigEndian32(array, 1);
  ::hyleon::pgwire::AppendBigEndian32(array, static_cast<uint32_t>(element.size()));
  array += element;

  std::string data(::hyleon::pgwire::kCopyBinarySignature);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendBigEndian32(data, 0);
  ::hyleon::pgwire::AppendCopyBinaryRowHeader(data, 1);
  ::hyleon::pgwire::AppendBigEndian32(data, static_cast<uint32_t>(array.size()));
  data += array;
  ::hyleon::pgwire::AppendBigEndian16(data, 0xFFFF);

  session.Write(data);
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kInvalidTextRepresentation)));
  REQUIRE((session.Error().message ==
           "Invalid Input Error: Failed to cast value: Could not convert string "
           "'abc' to INT32"));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));

  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a failed cleanup is merged through the single transaction failure entry",
          "[pgwire_copy_options]") {
  using ::hyleon::common::failure::FailureReport;
  using ::hyleon::common::failure::IsSqlstate;
  using ::hyleon::common::failure::MergeTransactionFailure;
  using ::hyleon::common::failure::TransactionFailureSqlstate;
  using ::hyleon::common::failure::TransactionStatementFailure;

  const FailureReport original{"COMMIT failed: Failed to commit: database is locked", "40001"};
  const FailureReport cleanup{
      "the COPY transaction could not be cleaned up: ROLLBACK failed: "
      "cannot rollback - no transaction is active",
      std::string(::hyleon::common::failure::sqlstate::kInternalError)};

  const FailureReport merged = MergeTransactionFailure(original, "COPY", cleanup, cleanup.sqlstate);
  REQUIRE((merged.message.rfind(original.message, 0) == 0));
  REQUIRE((merged.message.find(cleanup.message) != std::string::npos));
  REQUIRE((merged.sqlstate == std::string(::hyleon::common::failure::sqlstate::kInternalError)));

  const FailureReport uncommitted =
      MergeTransactionFailure(original, "COPY", cleanup, original.sqlstate);
  REQUIRE((uncommitted.message.find(cleanup.message) != std::string::npos));
  REQUIRE((uncommitted.sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kSerializationFailure)));

  const FailureReport only_cleanup =
      MergeTransactionFailure(FailureReport{}, "COPY", cleanup, cleanup.sqlstate);
  REQUIRE(
      (only_cleanup.message == "the COPY transaction could not be cleaned up: " + cleanup.message));
  REQUIRE((only_cleanup.sqlstate == cleanup.sqlstate));

  const FailureReport no_cleanup =
      MergeTransactionFailure(original, "COPY", FailureReport{}, original.sqlstate);
  REQUIRE((no_cleanup.message == original.message));
  REQUIRE((no_cleanup.sqlstate == original.sqlstate));

  REQUIRE(IsSqlstate("40001"));
  REQUIRE(!IsSqlstate("the driver gave no reason"));
  REQUIRE(!IsSqlstate("40001 "));
  REQUIRE((TransactionFailureSqlstate("40001") == "40001"));
  REQUIRE((TransactionFailureSqlstate("the driver gave no reason") ==
           ::hyleon::common::failure::sqlstate::kInternalError));
  REQUIRE((TransactionStatementFailure("ROLLBACK", "40001", "could not serialize access") ==
           "ROLLBACK failed: could not serialize access (SQLSTATE 40001)"));
  REQUIRE((TransactionStatementFailure("COMMIT", "Failed to commit") ==
           "COMMIT failed: Failed to commit"));
}

void RequireRollbackFailureMergedIntoCopyError(const CopyInSession& session) {
  REQUIRE((session.Error().message.rfind("COMMIT failed: ", 0) == 0));
  REQUIRE((session.Error().message.find("Failed to commit") != std::string::npos));
  REQUIRE((session.Error().message.find("the COPY transaction could not be cleaned up: ROLLBACK "
                                        "failed: ") != std::string::npos));
  REQUIRE((session.Error().message.find("cannot rollback - no transaction is active") !=
           std::string::npos));
  REQUIRE((session.Error().sqlstate ==
           std::string(::hyleon::common::failure::sqlstate::kNoActiveSqlTransaction)));
}

void RequireNoRollbackLeftBehind(CopyInSession& session) {
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("a binary COPY merges a failed rollback into the COPY error", "[pgwire_copy_options]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-binary-rollback-failure";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);

  CopyInSession session(CopyInto("t", CopyOptions::Format::Binary), TwoColumns(),
                        "CREATE TABLE t (a INTEGER, b VARCHAR)", std::nullopt,
                        (directory / "copy.duckdb").string());
  session.Write(BinaryCopyRecords(2, 0, 0));

  std::uintmax_t wal_size = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().extension() == ".wal") {
      wal_size = std::filesystem::file_size(entry.path());
    }
  }
  REQUIRE((wal_size > 0));

  bool loaded = true;
  {
    const FileSizeLimit limit(wal_size + 8);
    REQUIRE(limit.Active());
    loaded = session.TryLoad();
  }
  REQUIRE(!loaded);
  RequireRollbackFailureMergedIntoCopyError(session);
  RequireNoRollbackLeftBehind(session);

  std::filesystem::remove_all(directory);
}

TEST_CASE("E string escapes in the COPY options", "[pgwire_copy_options]") {
  const CopyRequest parenthesized =
      Parsed("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\x1f', NULL E'\\x00')");
  REQUIRE((parenthesized.options.delimiter == '\x1f'));
  REQUIRE((parenthesized.options.null_string == std::string("\0", 1)));

  const CopyRequest octal = Parsed("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\101')");
  REQUIRE((octal.options.delimiter == 'A'));

  const CopyRequest unicode = Parsed("COPY t FROM STDIN (FORMAT csv, NULL E'\\u00e9')");
  REQUIRE((unicode.options.null_string == std::string("\xc3\xa9", 2)));

  const CopyRequest vertical_tab = Parsed("COPY t TO STDOUT (FORMAT csv, NULL E'\\v')");
  REQUIRE((vertical_tab.options.null_string == "\v"));

  const CopyRequest legacy_delimiter = Parsed("COPY t FROM STDIN CSV DELIMITER E'\\x1f'");
  REQUIRE((legacy_delimiter.options.delimiter == '\x1f'));

  const CopyRequest legacy_null = Parsed("COPY t FROM STDIN CSV NULL E'\\x00'");
  REQUIRE((legacy_null.options.null_string == std::string("\0", 1)));

  const CopyRequest hex_path =
      Parsed("COPY t TO E'/tmp/hyleon_copy_\\x65scape.bin' (FORMAT binary)");
  REQUIRE((hex_path.path == "/tmp/hyleon_copy_escape.bin"));

  const CopyRequest unicode_path =
      Parsed("COPY t FROM E'/tmp/hyleon_copy_\\u002ebin' (FORMAT binary)");
  REQUIRE((unicode_path.path == "/tmp/hyleon_copy_.bin"));

  CopyRequest statement;
  CopyError error;
  REQUIRE((ParseCopyStatement("COPY t FROM STDIN (FORMAT csv, DELIMITER E'\\u00zz')", statement,
                              error) == CopyParseOutcome::Rejected));
  REQUIRE((error.sqlstate == std::string(::hyleon::common::failure::sqlstate::kSyntaxError)));

  CopyError legacy_error;
  REQUIRE((ParseCopyStatement("COPY t FROM STDIN CSV DELIMITER E'\\uD83D'", statement,
                              legacy_error) == CopyParseOutcome::Rejected));
  REQUIRE(
      (legacy_error.sqlstate == std::string(::hyleon::common::failure::sqlstate::kSyntaxError)));
}
