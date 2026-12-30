#include "duckdb/hyleon/functions/mcap/mcap_copy.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

#include "duckdb/hyleon/extension/copy_options.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_options.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/map_vector.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/hyleon/storage/io_transfer.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;
using namespace ::hyleon::pgwire;

namespace duckdb::hyleon::functions::mcap {
namespace {

using duckdb::hyleon::extension::BoolOption;
using duckdb::hyleon::extension::CopyOptionTable;
using duckdb::hyleon::extension::FindColumn;
using duckdb::hyleon::extension::StringOption;

struct McapCopyBindData : public FunctionData {
  idx_t topic_column = DConstants::INVALID_INDEX;
  idx_t data_column = DConstants::INVALID_INDEX;
  idx_t time_column = DConstants::INVALID_INDEX;
  idx_t schema_name_column = DConstants::INVALID_INDEX;
  idx_t schema_encoding_column = DConstants::INVALID_INDEX;
  idx_t schema_data_column = DConstants::INVALID_INDEX;
  idx_t message_encoding_column = DConstants::INVALID_INDEX;
  idx_t publish_time_column = DConstants::INVALID_INDEX;
  idx_t sequence_column = DConstants::INVALID_INDEX;
  idx_t metadata_column = DConstants::INVALID_INDEX;
  string schema_name;
  string schema_encoding;
  string schema_data;
  string message_encoding;
  string profile;
  string library;
  string channels_query;
  std::map<std::string, std::string> topic_map;
  string target_path;
  bool append = false;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    return make_uniq<McapCopyBindData>(*this);
  }

  [[nodiscard]] bool Equals(const FunctionData& other) const override {
    const auto& that = other.Cast<McapCopyBindData>();
    return topic_column == that.topic_column && data_column == that.data_column &&
           time_column == that.time_column && schema_name_column == that.schema_name_column &&
           schema_encoding_column == that.schema_encoding_column &&
           schema_data_column == that.schema_data_column &&
           message_encoding_column == that.message_encoding_column &&
           publish_time_column == that.publish_time_column &&
           sequence_column == that.sequence_column && metadata_column == that.metadata_column &&
           schema_name == that.schema_name && schema_encoding == that.schema_encoding &&
           schema_data == that.schema_data && message_encoding == that.message_encoding &&
           profile == that.profile && library == that.library &&
           channels_query == that.channels_query && topic_map == that.topic_map &&
           target_path == that.target_path && append == that.append;
  }
};

struct McapCopyGlobalState : public GlobalFunctionData {
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  std::set<std::string> unmapped_topics;
};

class TopicMapParser {
public:
  explicit TopicMapParser(std::string text) : text_(std::move(text)) {}

  std::map<std::string, std::string> Parse() {
    SkipSpace();
    Expect('{');
    std::map<std::string, std::string> topic_map;
    SkipSpace();
    if (Peek() == '}') {
      position_++;
    } else {
      while (true) {
        const auto key = ParseString();
        if (key.empty()) {
          Fail("a topic name is empty");
        }
        Expect(':');
        const auto value = ParseString();
        if (value.empty()) {
          Fail("a mapped topic name is empty");
        }
        topic_map[key] = value;
        SkipSpace();
        if (Peek() == ',') {
          position_++;
          continue;
        }
        Expect('}');
        break;
      }
    }
    SkipSpace();
    if (position_ != text_.size()) {
      Fail("the object ends before the option text does");
    }
    return topic_map;
  }

private:
  [[noreturn]] void Fail(const std::string& why) const {
    throw InvalidInputException(
        "TOPIC_MAP must be a JSON object that maps topic names to topic names: %s at byte %llu",
        why, position_);
  }

  [[nodiscard]] bool AtEnd() const {
    return position_ >= text_.size();
  }

  [[nodiscard]] char Peek() const {
    return AtEnd() ? '\0' : text_[position_];
  }

  void SkipSpace() {
    position_ = ::hyleon::common::text::SkipSpace(text_, position_);
  }

  void Expect(char wanted) {
    if (Peek() != wanted) {
      Fail(std::string("expected '") + wanted + "'");
    }
    position_++;
  }

  std::string ParseString() {
    SkipSpace();
    if (Peek() != '"') {
      Fail("expected a quoted string");
    }
    position_++;
    std::string value;
    while (true) {
      if (AtEnd()) {
        Fail("a string does not end");
      }
      const auto byte = text_[position_++];
      if (byte == '"') {
        return value;
      }
      if (byte == '\\') {
        if (AtEnd()) {
          Fail("an escape does not end");
        }
        const auto escaped = text_[position_++];
        if (escaped != '"' && escaped != '\\') {
          Fail(std::string("the escape for '") + escaped +
               "' is not supported: a topic map only escapes the quote and the backslash");
        }
        value.push_back(escaped);
        continue;
      }
      if (static_cast<unsigned char>(byte) < 0x20) {
        Fail("a topic name carries a control character");
      }
      value.push_back(byte);
    }
  }

  std::string text_;
  std::size_t position_ = 0;
};

std::string MappedTopic(const McapCopyBindData& bind, const std::string& topic,
                        std::set<std::string>& unmapped) {
  const auto found = bind.topic_map.find(topic);
  if (found == bind.topic_map.end()) {
    if (!bind.topic_map.empty()) {
      unmapped.insert(topic);
    }
    return topic;
  }
  return found->second;
}

string BytesOf(const DataChunk& chunk, idx_t column, idx_t row) {
  if (duckdb::hyleon::types::RowIsNull(chunk, column, row)) {
    return {};
  }
  return duckdb::hyleon::types::ReadString(chunk, column, row);
}

std::string TextAt(const Vector& vector, idx_t row) {
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  if (!format.validity.RowIsValid(index)) {
    return {};
  }
  const auto& entry = std::span<const string_t>(UnifiedVectorFormat::GetData<string_t>(format),
                                                vector.size())[index];
  return {entry.GetData(), entry.GetSize()};
}

std::map<std::string, std::string> MetadataOf(const DataChunk& chunk, idx_t column, idx_t row) {
  std::map<std::string, std::string> metadata;
  const auto& vector = chunk.data[column];
  if (duckdb::hyleon::types::RowIsNull(vector, row)) {
    return metadata;
  }
  const auto id = vector.GetType().id();
  if (id != LogicalTypeId::MAP && id != LogicalTypeId::LIST) {
    return metadata;
  }
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  const auto& entry = std::span<const list_entry_t>(
      UnifiedVectorFormat::GetData<list_entry_t>(format), vector.size())[index];
  const auto& child =
      id == LogicalTypeId::MAP ? MapVector::GetKeys(vector) : ListVector::GetChild(vector);
  const auto& value_child =
      id == LogicalTypeId::MAP ? MapVector::GetValues(vector) : ListVector::GetChild(vector);
  for (idx_t offset = 0; offset < entry.length; offset++) {
    const auto child_row = entry.offset + offset;
    if (duckdb::hyleon::types::RowIsNull(child, child_row) ||
        duckdb::hyleon::types::RowIsNull(value_child, child_row)) {
      continue;
    }
    if (child.GetType().id() != LogicalTypeId::VARCHAR ||
        value_child.GetType().id() != LogicalTypeId::VARCHAR) {
      continue;
    }
    metadata[TextAt(child, child_row)] = TextAt(value_child, child_row);
  }
  return metadata;
}
struct DeclaredChannel {
  uint16_t channel_id = 0;
  uint16_t schema_id = 0;
  std::string topic;
  std::string schema_name;
  std::string schema_encoding;
  std::string schema_data;
  std::string message_encoding;
  std::map<std::string, std::string> metadata;
};

idx_t FindResultColumn(const QueryResult& result, const char* first, const char* second = nullptr) {
  const auto& names = result.GetNames();
  for (idx_t index = 0; index < names.size(); index++) {
    if (names[index] == first || (second != nullptr && names[index] == second)) {
      return index;
    }
  }
  return DConstants::INVALID_INDEX;
}

std::string RequiredText(const DataChunk& chunk, idx_t column, idx_t row, const char* name) {
  if (duckdb::hyleon::types::RowIsNull(chunk, column, row)) {
    throw InvalidInputException("the CHANNELS statement returns a NULL %s", name);
  }
  return duckdb::hyleon::types::ReadString(chunk, column, row);
}

uint16_t RecordIdOf(const DataChunk& chunk, idx_t column, idx_t row, const char* name) {
  if (duckdb::hyleon::types::RowIsNull(chunk, column, row)) {
    throw InvalidInputException("the CHANNELS statement returns a NULL %s", name);
  }
  const auto id = duckdb::hyleon::types::ReadBigInt(chunk, column, row);
  if (id <= 0 || id > static_cast<int64_t>(std::numeric_limits<uint16_t>::max())) {
    throw InvalidInputException("%s %lld is not an mcap record id", name, id);
  }
  return static_cast<uint16_t>(id);
}

void DeclareChannels(ClientContext& context, const McapCopyBindData& bind,
                     duckdb::hyleon::functions::mcap::McapStreamWriter& writer,
                     std::set<std::string>& unmapped_topics) {
  if (bind.channels_query.empty()) {
    return;
  }
  Connection connection(*context.db);
  const auto result = connection.Query(bind.channels_query);
  if (::hyleon::common::failure::Failed(result.get())) {
    throw InvalidInputException("the CHANNELS statement failed: %s",
                                ::hyleon::common::failure::DescribeFailure(result.get()).message);
  }
  const auto channel_id_column = FindResultColumn(*result, "channel_id");
  const auto topic_column = FindResultColumn(*result, "topic");
  const auto schema_id_column = FindResultColumn(*result, "schema_id");
  const auto schema_name_column = FindResultColumn(*result, "schema_name", "name");
  const auto schema_encoding_column = FindResultColumn(*result, "schema_encoding", "encoding");
  const auto schema_data_column = FindResultColumn(*result, "schema_data", "data");
  const auto message_encoding_column = FindResultColumn(*result, "message_encoding");
  const auto metadata_column = FindResultColumn(*result, "metadata", "channel_metadata");
  if (channel_id_column == DConstants::INVALID_INDEX || topic_column == DConstants::INVALID_INDEX ||
      schema_id_column == DConstants::INVALID_INDEX ||
      schema_name_column == DConstants::INVALID_INDEX ||
      schema_encoding_column == DConstants::INVALID_INDEX ||
      schema_data_column == DConstants::INVALID_INDEX ||
      message_encoding_column == DConstants::INVALID_INDEX) {
    throw InvalidInputException(
        "the CHANNELS statement must select channel_id, topic, schema_id, schema_name, "
        "schema_encoding, schema_data and message_encoding");
  }

  std::vector<DeclaredChannel> declared;
  while (true) {
    auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    for (idx_t row = 0; row < chunk->size(); row++) {
      DeclaredChannel channel;
      channel.channel_id = RecordIdOf(*chunk, channel_id_column, row, "channel_id");
      channel.topic =
          MappedTopic(bind, RequiredText(*chunk, topic_column, row, "topic"), unmapped_topics);
      channel.schema_id = RecordIdOf(*chunk, schema_id_column, row, "schema_id");
      channel.schema_name = RequiredText(*chunk, schema_name_column, row, "schema_name");
      channel.schema_encoding =
          RequiredText(*chunk, schema_encoding_column, row, "schema_encoding");
      channel.schema_data = BytesOf(*chunk, schema_data_column, row);
      channel.message_encoding =
          RequiredText(*chunk, message_encoding_column, row, "message_encoding");
      if (metadata_column != DConstants::INVALID_INDEX) {
        channel.metadata = MetadataOf(*chunk, metadata_column, row);
      }
      declared.push_back(std::move(channel));
    }
  }

  for (const auto& channel : declared) {
    writer.DeclareSchema(channel.schema_id, channel.schema_name, channel.schema_encoding,
                         channel.schema_data);
  }
  for (const auto& channel : declared) {
    writer.DeclareChannel(channel.channel_id, channel.topic, channel.schema_id,
                          channel.message_encoding, channel.metadata);
  }
}

const CopyOptionTable& kMcapCopyOptions() {
  static const CopyOptionTable table = {
      {"schema", LogicalType::VARCHAR},      {"schema_encoding", LogicalType::VARCHAR},
      {"schema_data", LogicalType::VARCHAR}, {"message_encoding", LogicalType::VARCHAR},
      {"profile", LogicalType::VARCHAR},     {"library", LogicalType::VARCHAR},
      {"channels", LogicalType::VARCHAR},    {"topic_map", LogicalType::VARCHAR},
      {"source", LogicalType::VARCHAR},      {"mcap_append", LogicalType::BOOLEAN},
  };
  return table;
}

void McapCopyOptions([[maybe_unused]] ClientContext& context, CopyOptionsInput& input) {
  kMcapCopyOptions().Register(input);
}

unique_ptr<FunctionData> McapCopyBind(ClientContext& context, CopyFunctionBindInput& input,
                                      const vector<Identifier>& names,
                                      [[maybe_unused]] const vector<LogicalType>& sql_types) {
  auto bind = make_uniq<McapCopyBindData>();
  bind->topic_column = FindColumn(names, "topic");
  bind->data_column = FindColumn(names, "data");
  bind->time_column = FindColumn(names, "t_ns");
  if (bind->time_column == DConstants::INVALID_INDEX) {
    bind->time_column = FindColumn(names, "log_time_ns");
  }
  if (bind->topic_column == DConstants::INVALID_INDEX) {
    throw InvalidInputException(
        "COPY FORMAT mcap needs a topic column: the query must select one named topic");
  }
  if (bind->data_column == DConstants::INVALID_INDEX) {
    throw InvalidInputException(
        "COPY FORMAT mcap needs a data column: the query must select one named data");
  }
  bind->schema_name_column = FindColumn(names, "schema_name");
  bind->schema_encoding_column = FindColumn(names, "schema_encoding");
  bind->schema_data_column = FindColumn(names, "schema_data");
  bind->message_encoding_column = FindColumn(names, "message_encoding");
  bind->publish_time_column = FindColumn(names, "publish_time_ns");
  bind->sequence_column = FindColumn(names, "sequence");
  bind->metadata_column = FindColumn(names, "channel_metadata");
  bind->schema_name = StringOption(input.info, "schema", "");
  bind->schema_encoding = StringOption(input.info, "schema_encoding", "unknown");
  bind->schema_data = StringOption(input.info, "schema_data", "");
  bind->message_encoding = StringOption(input.info, "message_encoding", "unknown");
  bind->profile = StringOption(input.info, "profile", "");
  bind->library = StringOption(input.info, "library", "hyleon");
  bind->channels_query = StringOption(input.info, "channels", "");
  const auto topic_map = StringOption(input.info, "topic_map", "");
  if (!topic_map.empty()) {
    bind->topic_map = TopicMapParser(topic_map).Parse();
  }
  const auto source = StringOption(input.info, "source", "");
  if (!source.empty()) {
    const auto location = ResolveLanceObjectLocation(context, source);
    duckdb::hyleon::functions::mcap::RequireWritableContainer(
        *duckdb::hyleon::functions::mcap::OpenEpisodeSummary(location), "COPY FORMAT mcap");
  }
  bind->target_path = input.info.file_path;
  bind->append = BoolOption(input.info, "mcap_append");
  return bind;
}

void SeedAppendStagingFile(FileSystem& fs, const McapCopyBindData& bind, const string& file_path) {
  if (!bind.append || file_path == bind.target_path || !fs.FileExists(bind.target_path)) {
    return;
  }
  auto source = fs.OpenFile(bind.target_path, FileFlags::FILE_FLAGS_READ);
  auto staged = duckdb::hyleon::storage::OpenExclusiveFile(fs, file_path);
  duckdb::hyleon::storage::CopyFileBytes(fs, *source, *staged, bind.target_path);
  staged->Close();
}

unique_ptr<GlobalFunctionData> McapCopyInitGlobal(ClientContext& context, FunctionData& data,
                                                  const string& file_path) {
  auto& bind = data.Cast<McapCopyBindData>();
  auto state = make_uniq<McapCopyGlobalState>();
  auto& fs = FileSystem::GetFileSystem(context);
  SeedAppendStagingFile(fs, bind, file_path);
  state->writer.Open(fs, file_path, {.profile = bind.profile, .library = bind.library},
                     bind.append);
  DeclareChannels(context, bind, state->writer, state->unmapped_topics);
  return state;
}

struct McapCopyLocalState : public LocalFunctionData {};

unique_ptr<LocalFunctionData> McapCopyInitLocal([[maybe_unused]] ExecutionContext& context,
                                                [[maybe_unused]] FunctionData& data) {
  return make_uniq<McapCopyLocalState>();
}

void McapCopyCombine([[maybe_unused]] ExecutionContext& context,
                     [[maybe_unused]] FunctionData& data,
                     [[maybe_unused]] GlobalFunctionData& global,
                     [[maybe_unused]] LocalFunctionData& local) {}

void McapCopySink([[maybe_unused]] ExecutionContext& context, FunctionData& data,
                  GlobalFunctionData& global, [[maybe_unused]] LocalFunctionData& local,
                  DataChunk& input) {
  auto& bind = data.Cast<McapCopyBindData>();
  auto& state = global.Cast<McapCopyGlobalState>();
  const duckdb::hyleon::types::StringColumnReader topic_reader(input.data[bind.topic_column]);
  const duckdb::hyleon::types::StringColumnReader payload_reader(input.data[bind.data_column]);
  const auto bigint_reader =
      [&input](idx_t column) -> unique_ptr<duckdb::hyleon::types::BigIntColumnReader> {
    if (column == DConstants::INVALID_INDEX ||
        input.data[column].GetType().InternalType() != PhysicalType::INT64) {
      return nullptr;
    }
    return make_uniq<duckdb::hyleon::types::BigIntColumnReader>(input.data[column]);
  };
  const auto time_reader = bigint_reader(bind.time_column);
  const auto publish_time_reader = bigint_reader(bind.publish_time_column);
  const auto sequence_reader = bigint_reader(bind.sequence_column);
  const auto optional_bigint =
      [&input](const unique_ptr<duckdb::hyleon::types::BigIntColumnReader>& reader, idx_t column,
               idx_t row, int64_t& out) -> bool {
    if (column == DConstants::INVALID_INDEX) {
      return false;
    }
    if (reader == nullptr) {
      if (duckdb::hyleon::types::RowIsNull(input, column, row)) {
        return false;
      }
      out = duckdb::hyleon::types::ReadBigInt(input, column, row);
      return true;
    }
    if (reader->IsNull(row)) {
      return false;
    }
    out = reader->Get(row);
    return true;
  };
  for (idx_t row = 0; row < input.size(); row++) {
    if (topic_reader.IsNull(row) || payload_reader.IsNull(row)) {
      throw InvalidInputException("a message needs a topic and a payload, and row %llu has neither",
                                  row);
    }
    duckdb::hyleon::functions::mcap::McapMessage message;
    message.topic = MappedTopic(bind, std::string(topic_reader.Get(row)), state.unmapped_topics);
    message.payload_view = payload_reader.Get(row);
    message.schema_name = bind.schema_name;
    message.schema_encoding = bind.schema_encoding;
    message.schema_data = bind.schema_data;
    message.message_encoding = bind.message_encoding;
    if (bind.schema_name_column != DConstants::INVALID_INDEX) {
      message.schema_name = duckdb::hyleon::types::ReadString(input, bind.schema_name_column, row);
    }
    if (bind.schema_encoding_column != DConstants::INVALID_INDEX) {
      message.schema_encoding =
          duckdb::hyleon::types::ReadString(input, bind.schema_encoding_column, row);
    }
    if (bind.schema_data_column != DConstants::INVALID_INDEX) {
      message.schema_data = BytesOf(input, bind.schema_data_column, row);
    }
    if (bind.message_encoding_column != DConstants::INVALID_INDEX) {
      message.message_encoding =
          duckdb::hyleon::types::ReadString(input, bind.message_encoding_column, row);
    }
    if (bind.metadata_column != DConstants::INVALID_INDEX) {
      message.channel_metadata = MetadataOf(input, bind.metadata_column, row);
    }
    if (optional_bigint(time_reader, bind.time_column, row, message.log_time_ns) &&
        message.log_time_ns < 0) {
      throw InvalidInputException(
          "mcap: row %llu carries log_time_ns %lld, and a container only carries nanoseconds "
          "from 1970 on",
          row, message.log_time_ns);
    }
    if (optional_bigint(publish_time_reader, bind.publish_time_column, row,
                        message.publish_time_ns) &&
        message.publish_time_ns < 0) {
      throw InvalidInputException(
          "mcap: row %llu carries publish_time_ns %lld, and a container only carries "
          "nanoseconds from 1970 on",
          row, message.publish_time_ns);
    }
    int64_t sequence = 0;
    if (optional_bigint(sequence_reader, bind.sequence_column, row, sequence)) {
      if (sequence < 0 || sequence > std::numeric_limits<uint32_t>::max()) {
        throw InvalidInputException(
            "mcap: sequence is %lld, and a message sequence is a count from 0 to %llu", sequence,
            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()));
      }
      message.sequence = static_cast<uint32_t>(sequence);
      message.sequence_set = true;
    }
    state.writer.Write(message);
  }
}

void McapCopyFinalize(ClientContext& context, FunctionData& data, GlobalFunctionData& global) {
  auto& state = global.Cast<McapCopyGlobalState>();
  if (!state.unmapped_topics.empty()) {
    std::string message = "COPY FORMAT mcap: TOPIC_MAP left " +
                          std::to_string(state.unmapped_topics.size()) + " topic(s) as they are:";
    for (const auto& topic : state.unmapped_topics) {
      message += " ";
      message += topic;
    }
    ::hyleon::pgwire::LogServerDiagnostic(message);
  }
  state.writer.Finish();
  auto& bind = data.Cast<McapCopyBindData>();
  if (!bind.target_path.empty()) {
    duckdb::hyleon::functions::mcap::InvalidateMcapObjectCaches(
        ResolveLanceObjectLocation(context, bind.target_path));
  }
}

}

void RegisterMcapCopy(ExtensionLoader& loader) {
  duckdb::hyleon::functions::mcap::RegisterMcapOptions(loader.GetDatabaseInstance());
  CopyFunction copy("mcap");
  copy.copy_options = McapCopyOptions;
  copy.copy_to_bind = McapCopyBind;
  copy.copy_to_initialize_global = McapCopyInitGlobal;
  copy.copy_to_initialize_local = McapCopyInitLocal;
  copy.copy_to_sink = McapCopySink;
  copy.copy_to_combine = McapCopyCombine;
  copy.copy_to_finalize = McapCopyFinalize;
  loader.RegisterFunction(copy);
}

}
