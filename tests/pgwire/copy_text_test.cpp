#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/session.hpp"

#include "duckdb.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iosfwd>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "copy_test_support.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::testing;

namespace hyleon::pgwire {

bool ReadTextRecord(std::istream& in, bool& done, std::string& record, bool& complete,
                    std::string& message);

}

namespace {

using ::hyleon::pgwire::CopyError;
using ::hyleon::pgwire::CopyInWriter;
using ::hyleon::pgwire::CopyOptions;
using ::hyleon::pgwire::CopyRequest;
using ::hyleon::pgwire::CopyTempFiles;
using ::hyleon::pgwire::ReadTextRecord;
using ::hyleon::testing::BinaryCopyRecords;
using ::hyleon::testing::ByteaColumns;
using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::CopyInSession;
using ::hyleon::testing::CopyInto;
using ::hyleon::testing::CopyTable;
using ::hyleon::testing::DirectoryEntries;
using ::hyleon::testing::ReadFile;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::StartSession;
using ::hyleon::testing::TwoColumns;

#if defined(__APPLE__)
constexpr const char* kUnwritableTempDirectory = "/System/Library";
#else
constexpr const char* kUnwritableTempDirectory = "/proc";
#endif

std::vector<std::string> TextRecords(const std::string& input) {
  std::istringstream stream(input);
  bool done = false;
  std::vector<std::string> records;
  for (;;) {
    std::string record;
    bool complete = false;
    std::string message;
    REQUIRE(ReadTextRecord(stream, done, record, complete, message));
    REQUIRE(message.empty());
    if (!complete) {
      REQUIRE(done);
      return records;
    }
    records.push_back(record);
  }
}

TEST_CASE("COPY text records join an escaped carriage return newline", "[pgwire_copy_text]") {
  REQUIRE((TextRecords("1\tline1\\\r\nline2\r\n") == std::vector<std::string>{"1\tline1\nline2"}));
}

TEST_CASE("COPY text records end at an unescaped newline", "[pgwire_copy_text]") {
  REQUIRE((TextRecords("1\ta\r\n2\tb\r\n") == std::vector<std::string>{"1\ta", "2\tb"}));
}

TEST_CASE("COPY text records keep the fields after an escaped newline", "[pgwire_copy_text]") {
  REQUIRE((TextRecords("1\ta\\\nb\tc\n") == std::vector<std::string>{"1\ta\nb\tc"}));
}

TEST_CASE("COPY text records treat a trailing backslash at end of input as data",
          "[pgwire_copy_text]") {
  REQUIRE((TextRecords("1\ta\\") == std::vector<std::string>{"1\ta\\"}));
}

TEST_CASE("COPY text records stop at the end of copy marker", "[pgwire_copy_text]") {
  REQUIRE((TextRecords("1\ta\n\\.\n2\tb\n") == std::vector<std::string>{"1\ta"}));
}

TEST_CASE("COPY FROM text writes an escaped newline as one row", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  session.Write("1\tline1\\\nline2\n");
  session.Load(1);
  auto result = session.Query("SELECT a, b FROM t");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int32_t>() == 1));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "line1\nline2"));
}

TEST_CASE("COPY FROM text rejects a logical row that gains a column after an escaped newline",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  REQUIRE(session.TryWrite("1\ta\\\nb\tc\n"));
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "extra data after last expected column"));
  auto result = session.Connection().Query("SELECT count(*) FROM t");
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM text decodes bytea escapes into bytes", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text), ByteaColumns(),
                        "CREATE TABLE t (a INTEGER, b BLOB)");
  session.Write("1\t\\\\001\\\\377\\\\\\\\\n2\t\\\\x41\n3\tplain text\n");
  session.Load(3);
  auto result = session.Query("SELECT b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 3));
  REQUIRE((duckdb::StringValue::Get(result->Collection().GetValue(0, 0)) ==
           std::string("\x01\xff\\", 3)));
  REQUIRE((duckdb::StringValue::Get(result->Collection().GetValue(0, 1)) == std::string("A")));
  REQUIRE((duckdb::StringValue::Get(result->Collection().GetValue(0, 2)) == "plain text"));
}

TEST_CASE("COPY FROM text rejects a bytea escape that is not three octal digits",
          "[pgwire_copy_text]") {
  const std::vector<std::string> values = {"\\\\1", "\\\\12", "\\\\400", "\\\\777"};
  for (const std::string& value : values) {
    INFO(value);
    CopyInSession session(CopyInto("t", CopyOptions::Format::Text), ByteaColumns(),
                          "CREATE TABLE t (a INTEGER, b BLOB)");
    session.Write("1\t" + value + "\n");
    REQUIRE(!session.TryLoad());
    REQUIRE(
        (session.Error().sqlstate == std::string(::hyleon::common::kInvalidTextRepresentation)));
    REQUIRE((session.Error().message == "invalid input syntax for type bytea"));
    auto result = session.Connection().Query("SELECT count(*) FROM t");
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
  }
}

TEST_CASE("COPY FROM text decodes bytea hex escapes with letter digits", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text), ByteaColumns(),
                        "CREATE TABLE t (a INTEGER, b BLOB)");
  session.Write("1\t\\\\xDEAD\n2\t\\\\xbeef\n");
  session.Load(2);
  auto result = session.Query("SELECT b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((duckdb::StringValue::Get(result->Collection().GetValue(0, 0)) ==
           std::string("\xde\xad", 2)));
  REQUIRE((duckdb::StringValue::Get(result->Collection().GetValue(0, 1)) ==
           std::string("\xbe\xef", 2)));
}

TEST_CASE("COPY FROM text rejects a bytea hex escape that is not hexadecimal",
          "[pgwire_copy_text]") {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"\\\\x0", "invalid hexadecimal data: odd number of digits"},
      {"\\\\xzz", "invalid hexadecimal digit"},
      {"\\\\x0g", "invalid hexadecimal digit"},
  };
  for (const auto& [value, expected] : cases) {
    INFO(value);
    CopyInSession session(CopyInto("t", CopyOptions::Format::Text), ByteaColumns(),
                          "CREATE TABLE t (a INTEGER, b BLOB)");
    session.Write("1\t" + value + "\n");
    REQUIRE(!session.TryLoad());
    REQUIRE(
        (session.Error().sqlstate == std::string(::hyleon::common::kInvalidTextRepresentation)));
    REQUIRE((session.Error().message == expected));
    auto result = session.Connection().Query("SELECT count(*) FROM t");
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
  }
}

TEST_CASE("COPY FROM text names the column a short record stops at", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  session.Write("1\ta\n2\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "missing data for column \"b\""));
  auto result = session.Connection().Query("SELECT count(*) FROM t");
  REQUIRE(!result->HasError());
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM csv keeps a quoted newline inside one row", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,\"line1\nline2\"\n");
  session.Load(1);
  auto result = session.Query("SELECT a, b FROM t");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "line1\nline2"));
}

TEST_CASE("COPY FROM csv keeps no rows when a later row fails to load", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,ok\n2,\"abc\"def\n3,last\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kBadCopyFileFormat)));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto result = session.Query("SELECT count(*) FROM t");
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM csv keeps no rows when a later row has an unparsable value",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,ok\nnot_an_integer,bad\n3,last\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kInvalidTextRepresentation)));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto result = session.Query("SELECT count(*) FROM t");
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM text loads every row and leaves no open transaction", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  session.Write("1\tone\n2\ttwo\n3\tthree\n");
  session.Load(3);
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto result = session.Query("SELECT a, b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 3));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "one"));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == "two"));
  REQUIRE((result->Collection().GetValue(1, 2).ToString() == "three"));
}

TEST_CASE("COPY FROM text keeps field values that start or end with a double quote",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  session.Write("1\t\"abc\n2\t\"abc\"\n3\t\"\n4\t\"\"\n");
  session.Load(4);
  auto result = session.Query("SELECT b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 4));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "\"abc"));
  REQUIRE((result->Collection().GetValue(0, 1).ToString() == "\"abc\""));
  REQUIRE((result->Collection().GetValue(0, 2).ToString() == "\""));
  REQUIRE((result->Collection().GetValue(0, 3).ToString() == "\"\""));
}

TEST_CASE("COPY FROM csv keeps double quotes that are part of the field value",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,\"\"\"abc\"\n2,\"\"\"abc\"\"\"\n3,\"\"\"\"\n4,\"\"\"\"\"\"\n");
  session.Load(4);
  auto result = session.Query("SELECT b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 4));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "\"abc"));
  REQUIRE((result->Collection().GetValue(0, 1).ToString() == "\"abc\""));
  REQUIRE((result->Collection().GetValue(0, 2).ToString() == "\""));
  REQUIRE((result->Collection().GetValue(0, 3).ToString() == "\"\""));
}

TEST_CASE("COPY FROM text keeps no rows when a later row has an unparsable value",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  session.Write("1\tone\n2\ttwo\nnot_an_integer\tthree\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kInvalidTextRepresentation)));
  REQUIRE((!session.Connection().context->HasActiveTransaction()));
  auto result = session.Query("SELECT count(*) FROM t");
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM csv keeps no rows when a load fails inside a caller transaction",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  REQUIRE((!session.Connection().Query("BEGIN TRANSACTION")->HasError()));
  session.Write("1,ok\nnot_an_integer,bad\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Connection().context->HasActiveTransaction()));
  REQUIRE((!session.Connection().Query("ROLLBACK")->HasError()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM text joins a caller transaction without committing it", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  REQUIRE((!session.Connection().Query("BEGIN TRANSACTION")->HasError()));
  session.Write("1\tone\n2\ttwo\n");
  session.Load(2);
  REQUIRE((session.Connection().context->HasActiveTransaction()));
  REQUIRE((!session.Connection().Query("ROLLBACK")->HasError()));
  auto counted = session.Query("SELECT count(*) FROM t");
  REQUIRE((counted->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM csv keeps a quote inside an unquoted field", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,a\"b\n2,c\n");
  session.Load(2);
  auto result = session.Query("SELECT a, b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int32_t>() == 1));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "a\"b"));
  REQUIRE((result->Collection().GetValue(0, 1).GetValue<int32_t>() == 2));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == "c"));
}

TEST_CASE("COPY FROM csv treats balanced quotes in an unquoted field as data",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,a\"b\"c\n");
  session.Load(1);
  auto result = session.Query("SELECT a, b FROM t");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "a\"b\"c"));
}

TEST_CASE("COPY FROM csv keeps a doubled quote inside a quoted field", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,\"a\"\"b\"\n");
  session.Load(1);
  auto result = session.Query("SELECT a, b FROM t");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "a\"b"));
}

TEST_CASE("COPY FROM csv rejects extra data after a quoted field without keeping earlier rows",
          "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Csv));
  session.Write("1,ok\n2,\"abc\"def\n3,last\n");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "extra data after quoted field"));
  auto result = session.Connection().Query("SELECT count(*) FROM t");
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

TEST_CASE("COPY FROM csv honors a custom escape character", "[pgwire_copy_text]") {
  CopyRequest statement = CopyInto("t", CopyOptions::Format::Csv);
  statement.options.escape = '\\';
  statement.options.has_escape = true;
  CopyInSession session(statement);
  session.Write("1,\"a\\\"b\"\n2,c\"d\n");
  session.Load(2);
  auto result = session.Query("SELECT a, b FROM t ORDER BY a");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "a\"b"));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == "c\"d"));
}

TEST_CASE("COPY FROM text leaves a file and a symlink at candidate paths untouched",
          "[pgwire_copy_text]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-text-collision";
  const std::filesystem::path occupied_copy = directory / "hyleon-copy-collision.copy";
  const std::filesystem::path occupied_csv = directory / "hyleon-copy-collision.csv";
  const std::filesystem::path link_target = directory / "link-target";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    std::ofstream existing(occupied_copy, std::ios::binary);
    existing << "keep";
  }
  {
    std::ofstream target(link_target, std::ios::binary);
    target << "target";
  }
  std::filesystem::create_symlink(link_target, occupied_csv);
  CopyTable table;
  {
    CopyInWriter writer(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                        CopyTempFiles{directory.string(), "hyleon-copy-collision"});
    REQUIRE(writer.Valid());
    CopyError message;
    REQUIRE(writer.Write("2\ttwo\n", message));
    REQUIRE(message.message.empty());
    CopyError error;
    REQUIRE(writer.Load(table.Connection(), error));
    REQUIRE(error.message.empty());
    REQUIRE((writer.Rows() == 1));
    REQUIRE((ReadFile(occupied_copy) == "keep"));
    REQUIRE(std::filesystem::is_symlink(occupied_csv));
    REQUIRE((ReadFile(link_target) == "target"));
    REQUIRE(std::filesystem::exists(directory / "hyleon-copy-collision-1.copy"));
    REQUIRE(std::filesystem::exists(directory / "hyleon-copy-collision-1.csv"));
  }
  REQUIRE((ReadFile(occupied_copy) == "keep"));
  REQUIRE(std::filesystem::is_symlink(occupied_csv));
  REQUIRE((ReadFile(link_target) == "target"));
  REQUIRE((DirectoryEntries(directory).size() == 3));
  std::filesystem::remove_all(directory);
}

TEST_CASE("COPY FROM text uses the standard temp directory when the session sets none",
          "[pgwire_copy_text]") {
  const std::string prefix = "hyleon-copy-standard-temp";
  size_t before = 0;
  for (const auto& entry :
       std::filesystem::directory_iterator(std::filesystem::temp_directory_path())) {
    if (entry.path().filename().string().starts_with(prefix)) {
      before++;
    }
  }
  {
    const CopyInWriter writer(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                              CopyTempFiles{"", prefix});
    REQUIRE(writer.Valid());
    size_t staged = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(std::filesystem::temp_directory_path())) {
      if (entry.path().filename().string().starts_with(prefix)) {
        staged++;
      }
    }
    REQUIRE((staged == before + 2));
  }
  size_t after = 0;
  for (const auto& entry :
       std::filesystem::directory_iterator(std::filesystem::temp_directory_path())) {
    if (entry.path().filename().string().starts_with(prefix)) {
      after++;
    }
  }
  REQUIRE((after == before));
}

TEST_CASE("COPY FROM text reports a writer whose temporary file cannot be created",
          "[pgwire_copy_text]") {
  const CopyInWriter writer(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                            CopyTempFiles{kUnwritableTempDirectory, "hyleon-copy-unwritable"});
  REQUIRE_FALSE(writer.Valid());
  REQUIRE((writer.Rows() == 0));
}

TEST_CASE("COPY options keep every field when copied", "[pgwire_copy_text]") {
  CopyOptions options;
  options.format = CopyOptions::Format::Csv;
  options.header = true;
  options.delimiter = ';';
  options.quote = '\'';
  options.has_escape = true;
  options.escape = '\\';
  options.null_string = "NA";
  const CopyOptions copy = options;
  REQUIRE((copy.format == CopyOptions::Format::Csv));
  REQUIRE(copy.header);
  REQUIRE((copy.delimiter == ';'));
  REQUIRE((copy.quote == '\''));
  REQUIRE(copy.has_escape);
  REQUIRE((copy.escape == '\\'));
  REQUIRE((copy.null_string == "NA"));
}

TEST_CASE("COPY reports a temporary file it cannot create during a session", "[pgwire_copy_text]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.copy_unwritable_temp(a INTEGER, b VARCHAR)"));
  {
    duckdb::Connection connection(*deployment.database);
    auto applied =
        connection.Query(std::string("SET temp_directory = '") + kUnwritableTempDirectory + "'");
    REQUIRE((applied != nullptr));
    REQUIRE((!applied->HasError()));
    auto current = connection.Query("SELECT current_setting('temp_directory')");
    REQUIRE((current != nullptr));
    REQUIRE((!current->HasError()));
    REQUIRE((current->Collection().GetValue(0, 0).ToString() == kUnwritableTempDirectory));
  }

  RecordingSink handshake;
  const auto session_owner =
      StartSession(deployment.database,
                   SessionOptionsFor(deployment.default_catalog, deployment.default_catalog),
                   "hyleon_copy_unwritable_temp_test", handshake);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  RecordingSink stdin_started;
  REQUIRE(
      (session.TryStartCopyIn("COPY hyleon.main.copy_unwritable_temp FROM STDIN", false,
                              stdin_started) == ::hyleon::pgwire::Session::CopyOutcome::Failed));
  REQUIRE((stdin_started.ErrorSqlState() == std::string(::hyleon::common::kIoError)));
  REQUIRE((stdin_started.ErrorMessage().find(
               std::string("could not create a file for the COPY data in ") +
               kUnwritableTempDirectory + ":") == 0));

  const std::filesystem::path source =
      std::filesystem::temp_directory_path() / "hyleon-copy-unwritable-source.copy";
  {
    std::ofstream file(source, std::ios::binary | std::ios::trunc);
    REQUIRE(file.good());
    file << BinaryCopyRecords(1, 0);
  }
  RecordingSink file_sink;
  session.SimpleQuery(
      "COPY hyleon.main.copy_unwritable_temp FROM '" + source.string() + "' (FORMAT binary)",
      file_sink);
  REQUIRE((file_sink.ErrorSqlState() == std::string(::hyleon::common::kIoError)));
  REQUIRE(
      (file_sink.ErrorMessage().find(std::string("could not create a file for the COPY data in ") +
                                     kUnwritableTempDirectory + ":") == 0));
  std::filesystem::remove(source);
}

TEST_CASE("a session clears the temp directory the process already set for COPY",
          "[pgwire_copy_text]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-text-process-setting";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  {
    duckdb::DuckDB engine(nullptr);
    duckdb::Connection scope(engine);
    REQUIRE((!scope.Query("SET temp_directory = '" + directory.string() + "'")->HasError()));
  }
  {
    duckdb::DuckDB engine(nullptr);
    duckdb::Connection scope(engine);
    CopyError error;
    std::string resolved;
    REQUIRE_FALSE(::hyleon::pgwire::CurrentTempDirectory(scope, resolved, error));
    REQUIRE((error.sqlstate == std::string(::hyleon::common::kIoError)));
    REQUIRE((error.message.find("is not an absolute path to a directory") != std::string::npos));
    REQUIRE((!scope.Query("SET temp_directory = ''")->HasError()));
    resolved.clear();
    error = {};
    REQUIRE((::hyleon::pgwire::CurrentTempDirectory(scope, resolved, error)));
    REQUIRE((resolved.empty()));
  }
  std::filesystem::remove_all(directory);
}

TEST_CASE("COPY reads the intermediate file directory from the session setting",
          "[pgwire_copy_text]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-text-setting";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  CopyTable table;
  ::hyleon::pgwire::CopyError temp_error;
  std::string temp_directory;
  REQUIRE(
      (!table.Connection().Query("SET temp_directory = '" + directory.string() + "'")->HasError()));
  temp_directory.clear();
  temp_error = {};
  REQUIRE((::hyleon::pgwire::CurrentTempDirectory(table.Connection(), temp_directory, temp_error)));
  REQUIRE((temp_directory == directory.string()));
  temp_error = {};
  temp_directory.clear();
  REQUIRE((!table.Connection().Query("SET temp_directory = '.tmp'")->HasError()));
  temp_directory.clear();
  temp_error = {};
  REQUIRE_FALSE(
      ::hyleon::pgwire::CurrentTempDirectory(table.Connection(), temp_directory, temp_error));
  REQUIRE((temp_directory.empty()));
  REQUIRE((temp_error.sqlstate == std::string(::hyleon::common::kIoError)));
  REQUIRE((temp_error.message.find("is not an absolute path to a directory") != std::string::npos));
  std::filesystem::remove_all(directory);
}

TEST_CASE("COPY size-limit messages name the rejected input", "[pgwire_copy_text]") {
  REQUIRE((::hyleon::pgwire::CopyDataTooLargeMessage("record") ==
           "COPY record exceeds the maximum size of 1073741824 bytes"));
  REQUIRE((::hyleon::pgwire::CopyDataTooLargeMessage("field") ==
           "COPY field exceeds the maximum size of 1073741824 bytes"));
  REQUIRE((::hyleon::pgwire::CopyDataTooLargeMessage("file header extension") ==
           "COPY file header extension exceeds the maximum size of 1073741824 bytes"));
  REQUIRE((::hyleon::pgwire::kCopyReadFailedMessage == "could not read the COPY data"));
  REQUIRE((::hyleon::pgwire::kCopyReadBackFailedMessage == "could not read back the COPY data"));
}

TEST_CASE("COPY reports a read-back failure through one helper", "[pgwire_copy_text]") {
  ::hyleon::pgwire::CopyError error;
  REQUIRE_FALSE(::hyleon::pgwire::RejectCopyReadBack(error));
  REQUIRE((error.sqlstate == std::string(::hyleon::common::kIoError)));
  REQUIRE((error.message == std::string(::hyleon::pgwire::kCopyReadBackFailedMessage)));
  REQUIRE((error.message == "could not read back the COPY data"));
}

TEST_CASE("COPY FROM text rejects a record larger than the maximum size", "[pgwire_copy_text]") {
  CopyInSession session(CopyInto("t", CopyOptions::Format::Text));
  const std::string chunk(static_cast<size_t>(16) * 1024 * 1024, 'x');
  for (size_t written = 0; written < ::hyleon::pgwire::kCopyMaxDataSize; written += chunk.size()) {
    session.Write(chunk);
  }
  session.Write("x");
  REQUIRE(!session.TryLoad());
  REQUIRE((session.Error().sqlstate == std::string(::hyleon::common::kBadCopyFileFormat)));
  REQUIRE((session.Error().message == "COPY record exceeds the maximum size of 1073741824 bytes"));
  auto result = session.Connection().Query("SELECT count(*) FROM t");
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}

namespace {

std::string CopyFailureDirectory() {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-copy-text-failure";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  return directory.string();
}

void RequireStagedPairGone(const std::string& directory) {
  REQUIRE((::hyleon::testing::TempEntriesIn(directory).empty()));
}

}

TEST_CASE("a COPY FROM text whose staged files are reclaimed after a load", "[pgwire_copy_text]") {
  const std::string directory = CopyFailureDirectory();
  {
    CopyInWriter writer(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                        CopyTempFiles{directory, "hyleon-copy-failure"});
    REQUIRE(writer.Valid());
    CopyError message;
    REQUIRE(writer.Write("1\ta\n", message));
    REQUIRE(message.message.empty());
    CopyTable table;
    CopyError error;
    REQUIRE(writer.Load(table.Connection(), error));
    REQUIRE(error.message.empty());
    REQUIRE((writer.Rows() == 1));
  }
  RequireStagedPairGone(directory);
  std::filesystem::remove_all(directory);
}

TEST_CASE("a COPY FROM text whose load fails leaves no staged file behind", "[pgwire_copy_text]") {
  const std::string directory = CopyFailureDirectory();
  {
    CopyInWriter writer(CopyInto("missing_table", CopyOptions::Format::Text), TwoColumns(),
                        CopyTempFiles{directory, "hyleon-copy-failure"});
    REQUIRE(writer.Valid());
    CopyError message;
    REQUIRE(writer.Write("1\ta\n", message));
    REQUIRE(message.message.empty());
    CopyTable table;
    CopyError error;
    REQUIRE_FALSE(writer.Load(table.Connection(), error));
  }
  RequireStagedPairGone(directory);
  std::filesystem::remove_all(directory);
}

TEST_CASE("a COPY FROM text whose staged file is never loaded leaves nothing behind",
          "[pgwire_copy_text]") {
  const std::string directory = CopyFailureDirectory();
  const ::hyleon::testing::OpenDescriptors descriptors;
  for (int attempt = 0; attempt < 8; attempt++) {
    const CopyInWriter writer(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                              CopyTempFiles{directory, "hyleon-copy-abandoned"});
    REQUIRE(writer.Valid());
    CopyError message;
    REQUIRE(writer.Write("1\ta\n", message));
    REQUIRE(message.message.empty());
  }
  const auto added = descriptors.Added();
  RequireStagedPairGone(directory);
  std::filesystem::remove_all(directory);
  INFO("descriptors added: " << added);
  REQUIRE((added == 0));
}

TEST_CASE("repeated failing COPY FROM loads do not leak file descriptors", "[pgwire_copy_text]") {
  const std::string directory = CopyFailureDirectory();
  const ::hyleon::testing::OpenDescriptors descriptors;
  for (int attempt = 0; attempt < 64; attempt++) {
    CopyInSession session(CopyInto("t", CopyOptions::Format::Text), TwoColumns(),
                          "CREATE TABLE t (a INTEGER, b VARCHAR)",
                          CopyTempFiles{directory, "hyleon-copy-failure"});
    session.Write("1\ta\n2\n");
    REQUIRE(!session.TryLoad());
  }
  RequireStagedPairGone(directory);
  std::filesystem::remove_all(directory);
  INFO("descriptors added: " << descriptors.Added());
  REQUIRE((descriptors.Added() == 0));
}

}
