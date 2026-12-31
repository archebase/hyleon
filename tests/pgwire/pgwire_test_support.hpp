#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/session.hpp"

using namespace ::hyleon::pgwire;

namespace hyleon::testing {

template <typename Deployment>
bool Run(Deployment& deployment, const std::string& sql) {
  duckdb::Connection connection(*deployment.database);
  auto result = connection.Query(sql);
  return result != nullptr && !result->HasError();
}

inline duckdb::shared_ptr<duckdb::DuckDB> AttachedDatabase() {
  auto database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
  duckdb::Connection connection(*database);
  auto attached = connection.Query("ATTACH ':memory:' AS hyleon");
  REQUIRE((attached != nullptr));
  REQUIRE((!attached->HasError()));
  return database;
}

struct Deployment {
  std::string default_catalog = "hyleon";
  duckdb::shared_ptr<duckdb::DuckDB> database;

  explicit Deployment(duckdb::shared_ptr<duckdb::DuckDB> owned_database =
                          duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr))
      : database(std::move(owned_database)) {}
};

struct CatalogDeployment : Deployment {
  CatalogDeployment() : Deployment(AttachedDatabase()) {}
};

struct OwnTempDirectoryDeployment : Deployment {
  ~OwnTempDirectoryDeployment() {
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }

  explicit OwnTempDirectoryDeployment(const std::string& name)
      : Deployment(AttachedDatabase()), directory(std::filesystem::temp_directory_path() / name) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory);
    duckdb::Connection connection(*database);
    auto applied = connection.Query("SET temp_directory = '" + directory.string() + "'");
    REQUIRE((applied != nullptr));
    REQUIRE((!applied->HasError()));
  }

  OwnTempDirectoryDeployment(const OwnTempDirectoryDeployment&) = delete;
  OwnTempDirectoryDeployment& operator=(const OwnTempDirectoryDeployment&) = delete;
  OwnTempDirectoryDeployment(OwnTempDirectoryDeployment&&) = delete;
  OwnTempDirectoryDeployment& operator=(OwnTempDirectoryDeployment&&) = delete;

  std::filesystem::path directory;
};

inline std::string BinaryCopyRecords(std::size_t rows, std::size_t corrupt_row,
                                     std::size_t duplicate_row = 0) {
  std::string data(kCopyBinarySignature);
  AppendBigEndian32(data, 0);
  AppendBigEndian32(data, 0);
  for (std::size_t row = 1; row <= rows; row++) {
    if (row == corrupt_row) {
      AppendBigEndian16(data, 1);
      AppendBigEndian32(data, 0);
      continue;
    }
    const int32_t id = row == duplicate_row ? 1 : static_cast<int32_t>(row);
    const std::string label = "row" + std::to_string(row);
    AppendCopyBinaryRowHeader(data, 2);
    AppendBigEndian32(data, static_cast<uint32_t>(sizeof(id)));
    AppendBigEndian32(data, static_cast<uint32_t>(id));
    AppendBigEndian32(data, static_cast<uint32_t>(label.size()));
    data += label;
  }
  AppendBigEndian16(data, 0xFFFF);
  return data;
}

inline SessionOptions SessionOptionsFor(const std::string& catalog = "hyleon",
                                        const std::string& requested_catalog = {},
                                        const std::string& timezone = "UTC") {
  SessionOptions options;
  options.catalog = catalog;
  options.requested_catalog = requested_catalog;
  options.user = "hyleon";
  options.timezone = timezone;
  return options;
}

inline std::unique_ptr<Session> StartSession(const duckdb::shared_ptr<duckdb::DuckDB>& database,
                                             SessionOptions options,
                                             const std::string& application_name,
                                             MessageSink& sink) {
  auto session = std::make_unique<Session>(database, std::move(options));
  if (!session->Start(application_name, sink)) {
    return nullptr;
  }
  return session;
}

class RecordingSink final : public MessageSink {
public:
  void Send(Buffer& messages) override {
    sent_.append(messages.Data());
    messages.Clear();
  }

  void Reset() {
    sent_.clear();
  }

  [[nodiscard]] std::string ErrorSqlState() const {
    return FieldOfMessage<'E'>('C');
  }

  [[nodiscard]] std::string ErrorMessage() const {
    return FieldOfMessage<'E'>('M');
  }

  [[nodiscard]] std::string NoticeSqlState() const {
    return FieldOfMessage<'N'>('C');
  }

  [[nodiscard]] std::string NoticeMessage() const {
    return FieldOfMessage<'N'>('M');
  }

  [[nodiscard]] std::string NoticeMessageAt(std::size_t wanted_index) const {
    std::size_t position = 0;
    std::size_t seen = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const auto length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        return {};
      }
      const std::string payload = sent_.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != 'N') {
        continue;
      }
      if (seen == wanted_index) {
        return Field(payload, 'M');
      }
      seen++;
    }
    return {};
  }

  [[nodiscard]] std::string FirstTextValue() const {
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const auto length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        return {};
      }
      const std::string payload = sent_.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != 'D' || payload.size() < 6) {
        continue;
      }
      const auto field_length = static_cast<int32_t>(ReadBigEndianUInt32(payload, 2));
      if (field_length < 0 || payload.size() < 6 + static_cast<std::size_t>(field_length)) {
        return {};
      }
      return payload.substr(6, static_cast<std::size_t>(field_length));
    }
    return {};
  }

  [[nodiscard]] std::vector<std::optional<std::string>> FirstColumnValues() const {
    std::vector<std::optional<std::string>> values;
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::size_t payload = position + 5;
      const std::size_t end = position + 1 + static_cast<std::size_t>(length);
      position = end;
      if (kind != 'D' || payload + 6 > end) {
        continue;
      }
      const int32_t field_length = BigEndianInt32(payload + 2);
      if (field_length == -1) {
        values.emplace_back(std::nullopt);
      } else if (field_length >= 0 && payload + 6 + static_cast<std::size_t>(field_length) <= end) {
        values.emplace_back(sent_.substr(payload + 6, static_cast<std::size_t>(field_length)));
      }
    }
    return values;
  }

  [[nodiscard]] std::tuple<std::string, int32_t, int32_t> FirstField() const {
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::size_t payload = position + 5;
      const std::size_t end = position + 1 + static_cast<std::size_t>(length);
      position = end;
      if (kind != 'T' || payload + 3 > end) {
        continue;
      }
      const std::size_t name_end = sent_.find('\0', payload + 2);
      if (name_end == std::string::npos || name_end + 19 > end) {
        break;
      }
      const std::size_t fields = name_end + 1;
      return {sent_.substr(payload + 2, name_end - payload - 2), BigEndianInt32(fields + 6),
              BigEndianInt32(fields + 12)};
    }
    return {"", 0, 0};
  }

  [[nodiscard]] int16_t FirstFieldFormat() const {
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::size_t payload = position + 5;
      const std::size_t end = position + 1 + static_cast<std::size_t>(length);
      position = end;
      if (kind != 'T' || payload + 3 > end) {
        continue;
      }
      const std::size_t name_end = sent_.find('\0', payload + 2);
      if (name_end == std::string::npos || name_end + 19 > end) {
        break;
      }
      return BigEndianInt16(name_end + 1 + 16);
    }
    return -1;
  }

  [[nodiscard]] std::size_t MessageCount(char kind) const {
    std::size_t count = 0;
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char current = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      if (current == kind) {
        count++;
      }
      position += 1 + static_cast<std::size_t>(length);
    }
    return count;
  }

  [[nodiscard]] std::size_t NoticeCount() const {
    return MessageCount('N');
  }

  [[nodiscard]] std::string CommandTag() const {
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::string payload = sent_.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != 'C') {
        continue;
      }
      return payload.substr(0, payload.find('\0'));
    }
    return {};
  }

  [[nodiscard]] std::vector<std::string> CommandTags() const {
    std::vector<std::string> tags;
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::string payload = sent_.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind == 'C') {
        tags.emplace_back(payload.substr(0, payload.find('\0')));
      }
    }
    return tags;
  }

  [[nodiscard]] std::string MessageKinds() const {
    std::string kinds;
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      kinds.push_back(kind);
      position += 1 + static_cast<std::size_t>(length);
    }
    return kinds;
  }

  [[nodiscard]] std::string CopyData() const {
    std::string data;
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const int32_t length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        break;
      }
      const std::size_t payload = position + 5;
      const std::size_t end = position + 1 + static_cast<std::size_t>(length);
      position = end;
      if (kind == 'd') {
        data.append(sent_, payload, end - payload);
      }
    }
    return data;
  }

private:
  [[nodiscard]] int16_t BigEndianInt16(std::size_t at) const {
    return static_cast<int16_t>(ReadBigEndianUInt16(sent_, at));
  }

  [[nodiscard]] int32_t BigEndianInt32(std::size_t at) const {
    return static_cast<int32_t>(ReadBigEndianUInt32(sent_, at));
  }

  static std::string Field(const std::string& payload, char wanted) {
    std::size_t position = 0;
    while (position < payload.size() && payload[position] != '\0') {
      const char code = payload[position++];
      const auto end = payload.find('\0', position);
      if (end == std::string::npos) {
        return {};
      }
      if (code == wanted) {
        return payload.substr(position, end - position);
      }
      position = end + 1;
    }
    return {};
  }

  template <char Kind>
  [[nodiscard]] std::string FieldOfMessage(char wanted) const {
    std::size_t position = 0;
    while (position + 5 <= sent_.size()) {
      const char kind = sent_[position];
      const auto length = BigEndianInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent_.size()) {
        return {};
      }
      const std::string payload = sent_.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != Kind) {
        continue;
      }
      return Field(payload, wanted);
    }
    return {};
  }

  std::string sent_;
};

class DiscardingSink final : public MessageSink {
public:
  void Send(Buffer& messages) override {
    delivered_ += messages.Size();
    messages.Clear();
  }

  [[nodiscard]] std::size_t DeliveredBytes() const {
    return delivered_;
  }

private:
  std::size_t delivered_ = 0;
};

inline std::string SqlStateOf(Session& session, const std::string& sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  return sink.ErrorSqlState();
}

inline std::string TextOf(Session& session, const std::string& sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  REQUIRE(sink.ErrorSqlState().empty());
  return sink.FirstTextValue();
}

class ExtendedClient {
public:
  explicit ExtendedClient(Session& session) : session_(&session) {}

  std::string Parse(const std::string& name, const std::string& sql) {
    RecordingSink sink;
    ::hyleon::pgwire::ParseMessage message;
    message.name = name;
    message.sql = sql;
    session_->Parse(message, sink);
    return sink.ErrorSqlState();
  }

  std::string Bind(const std::string& portal, const std::string& statement) {
    RecordingSink sink;
    ::hyleon::pgwire::BindMessage message;
    message.portal = portal;
    message.statement = statement;
    session_->Bind(message, sink);
    return sink.ErrorSqlState();
  }

  std::string Execute(const std::string& portal) {
    RecordingSink sink;
    ::hyleon::pgwire::ExecuteMessage message;
    message.portal = portal;
    session_->Execute(message, sink);
    session_->Sync(sink);
    return sink.ErrorSqlState();
  }

protected:
  Session* session_;
};

}
