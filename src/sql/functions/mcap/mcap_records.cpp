#include "hyleon/sql/functions/mcap_records.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/sql/functions/mcap_channel_plan.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_function_common.hpp"
#include "hyleon/sql/functions/mcap_row_writer.hpp"
#include "hyleon/sql/functions/mcap_source.hpp"
#include "hyleon/types/hyleon_types.hpp"

using namespace ::duckdb;
using namespace hyleon::types;

namespace hyleon::sql {
namespace {

struct RecordsBindData : TableFunctionData {
  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }

  LanceObjectLocation location;
  std::shared_ptr<const McapSummary> summary;
  std::unordered_map<uint16_t, std::string> topics;
  uint64_t size = 0;
};

struct RowsState : GlobalTableFunctionState {
  bool filled = false;
  idx_t schema_index = 0;
  idx_t channel_index = 0;
};

struct MessagesState : GlobalTableFunctionState {
  idx_t chunk_index = 0;
  std::unordered_map<uint16_t, std::string> topics;
  uint64_t next_offset = 0;
  uint64_t required_bytes = 0;
  bool finished = false;
  bool chunk_pending = false;
  std::string pending_chunk;
  uint64_t pending_chunk_offset = 0;
  idx_t pending_skip = 0;
};

unique_ptr<FunctionData> BindRecords(ClientContext& context, TableFunctionBindInput& input,
                                     const char* function, bool index_data_section) {
  const auto location = ResolveEpisodeLocation(context, input, function, true);
  auto bind = make_uniq<RecordsBindData>();
  bind->location = location;
  bind->size = McapObjectSize(bind->location);
  auto summary = OpenEpisodeSummary(bind->location);
  if (index_data_section && !McapChannelPlan::DeclaredChannels(*summary)) {
    auto indexed = std::make_shared<McapSummary>(*summary);
    IndexDataSection(bind->location, bind->size, *indexed);
    bind->summary = std::move(indexed);
  } else {
    bind->summary = std::move(summary);
  }
  for (const auto& channel : bind->summary->channels) {
    bind->topics[channel.channel_id] = channel.topic;
  }
  return bind;
}

unique_ptr<FunctionData> SchemasBind(ClientContext& context, TableFunctionBindInput& input,
                                     vector<duckdb::LogicalType>& return_types,
                                     vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::INTEGER, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BLOB,
                  duckdb::LogicalType::BIGINT};
  names = {"schema_id", "name", "encoding", "data", "data_bytes"};
  return BindRecords(context, input, "mcap_schemas", true);
}

unique_ptr<FunctionData> ChannelsBind(ClientContext& context, TableFunctionBindInput& input,
                                      vector<duckdb::LogicalType>& return_types,
                                      vector<Identifier>& names) {
  return_types = {
      duckdb::LogicalType::INTEGER, duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER,
      duckdb::LogicalType::VARCHAR,
      duckdb::LogicalType::MAP(duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR)};
  names = {"channel_id", "topic", "schema_id", "message_encoding", "metadata"};
  return BindRecords(context, input, "mcap_channels", true);
}

unique_ptr<FunctionData> MessagesBind(ClientContext& context, TableFunctionBindInput& input,
                                      vector<duckdb::LogicalType>& return_types,
                                      vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::INTEGER, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT};
  names = {"channel_id",      "topic", "sequence",    "log_time_ns",
           "publish_time_ns", "data",  "byte_offset", "chunk_offset"};
  return BindRecords(context, input, "mcap_messages", true);
}

unique_ptr<GlobalTableFunctionState> InitRows([[maybe_unused]] ClientContext& context,
                                              [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<RowsState>();
}

unique_ptr<GlobalTableFunctionState> InitMessages([[maybe_unused]] ClientContext& context,
                                                  TableFunctionInitInput& input) {
  auto state = make_uniq<MessagesState>();
  if (input.bind_data) {
    state->topics = input.bind_data->Cast<RecordsBindData>().topics;
  }
  return state;
}

void AppendSchemaRow(uint16_t schema_id, std::string_view name, std::string_view encoding,
                     std::string_view data, McapRowWriter& writer) {
  writer.Append(static_cast<int32_t>(schema_id));
  writer.Append(name);
  writer.Append(encoding);
  writer.Append(data.data(), static_cast<idx_t>(data.size()));
  writer.Append(static_cast<int64_t>(data.size()));
}

void AppendMapRow(const std::vector<std::pair<std::string, std::string>>& metadata,
                  McapRowWriter& writer) {
  auto& vector = writer.NextVector();
  const auto offset = McapRowWriter::ReserveListChild(vector, static_cast<idx_t>(metadata.size()));
  auto& entries = ListVector::GetChildMutable(vector);
  auto& keys = StructVector::GetEntries(entries)[0];
  auto& values = StructVector::GetEntries(entries)[1];
  const auto child_capacity = ListVector::GetListCapacity(vector);
  const std::span<string_t> key_rows(FlatVector::GetDataMutable<string_t>(keys), child_capacity);
  const std::span<string_t> value_rows(FlatVector::GetDataMutable<string_t>(values),
                                       child_capacity);
  const std::span<list_entry_t> entry_rows(FlatVector::GetDataMutable<list_entry_t>(vector),
                                           vector.size());
  idx_t index = 0;
  for (const auto& entry : metadata) {
    key_rows[offset + index] = StringVector::AddString(keys, entry.first);
    value_rows[offset + index] = StringVector::AddString(values, entry.second);
    index++;
  }
  entry_rows[writer.Row()] = {offset, static_cast<uint64_t>(metadata.size())};
}

void AppendChannelRow(uint16_t channel_id, std::string_view topic, uint16_t schema_id,
                      std::string_view message_encoding,
                      const std::vector<std::pair<std::string, std::string>>& metadata,
                      McapRowWriter& writer) {
  writer.Append(static_cast<int32_t>(channel_id));
  writer.Append(topic);
  writer.Append(static_cast<int32_t>(schema_id));
  writer.Append(message_encoding);
  AppendMapRow(metadata, writer);
}

template <class ROW, class APPEND_RECORD, class APPEND_ROW>
void EmitSummaryRows(const RecordsBindData& bind, RowsState& state, McapRowWriter& writer,
                     McapRecord::Kind kind, const std::vector<ROW>& rows, idx_t& cursor,
                     const APPEND_RECORD& append_record, const APPEND_ROW& append_row) {
  idx_t produced = 0;
  if (!state.filled && rows.empty() && bind.summary->chunks.empty()) {
    VisitMcapObjectRecords(bind.location, bind.size, [&](const McapRecord& record) {
      if (record.kind != kind || produced >= writer.RowCapacity()) {
        return true;
      }
      writer.SetRow(produced++);
      append_record(record);
      return true;
    });
    state.filled = true;
    writer.Finish(produced);
    return;
  }
  while (produced < writer.RowCapacity() && cursor < rows.size()) {
    writer.SetRow(produced++);
    append_row(rows[cursor++]);
  }
  writer.Finish(produced);
}

void SchemasScan([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                 DataChunk& output) {
  const auto& bind = input.bind_data->Cast<RecordsBindData>();
  auto& state = input.global_state->Cast<RowsState>();
  McapRowWriter writer(output);
  EmitSummaryRows(
      bind, state, writer, McapRecord::Kind::Schema, bind.summary->schemas, state.schema_index,
      [&](const McapRecord& record) {
        AppendSchemaRow(record.schema_id, record.name, record.schema_encoding, record.schema_data,
                        writer);
      },
      [&](const McapSchemaRecord& schema) {
        AppendSchemaRow(schema.schema_id, schema.name, schema.encoding, schema.data, writer);
      });
}

void ChannelsScan([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                  DataChunk& output) {
  const auto& bind = input.bind_data->Cast<RecordsBindData>();
  auto& state = input.global_state->Cast<RowsState>();
  McapRowWriter writer(output);
  EmitSummaryRows(
      bind, state, writer, McapRecord::Kind::Channel, bind.summary->channels, state.channel_index,
      [&](const McapRecord& record) {
        AppendChannelRow(record.channel_id, record.topic, record.schema_id, record.message_encoding,
                         record.metadata, writer);
      },
      [&](const McapChannelSummary& channel) {
        AppendChannelRow(channel.channel_id, channel.topic, channel.schema_id,
                         channel.message_encoding, channel.metadata, writer);
      });
}

void AppendMessageRow(const MessagesState& state, const McapRecord& record, McapRowWriter& writer) {
  writer.Append(static_cast<int32_t>(record.channel_id));
  const auto topic = state.topics.find(record.channel_id);
  if (topic == state.topics.end()) {
    writer.Append(std::string());
  } else {
    writer.Append(topic->second);
  }
  writer.Append(static_cast<int64_t>(record.sequence));
  writer.Append(CheckedNs(record.log_time_ns));
  writer.Append(CheckedNs(record.publish_time_ns));
  writer.Append(record.payload.data(), record.payload.size());
  writer.Append(static_cast<int64_t>(record.byte_offset));
  if (record.chunk_offset == 0) {
    writer.AppendNull();
  } else {
    writer.Append(static_cast<int64_t>(record.chunk_offset));
  }
}

bool LoadMessageWindow(const RecordsBindData& bind, MessagesState& state, McapRowWriter& writer,
                       idx_t& produced) {
  const auto entered = produced;
  const auto capacity = writer.RowCapacity();
  while (produced < capacity) {
    if (state.finished || state.next_offset >= bind.size) {
      state.finished = true;
      return produced != entered;
    }
    auto length = state.required_bytes > kMcapRecordWindowBytes ? state.required_bytes
                                                                : kMcapRecordWindowBytes;
    const auto remaining = bind.size - state.next_offset;
    if (length > remaining) {
      length = remaining;
    }
    const auto window = ReadMcapObjectRange(bind.location, state.next_offset, length);
    const auto progress =
        VisitMcapRecordWindow(window, state.next_offset, bind.size, [&](const McapRecord& record) {
          if (record.kind == McapRecord::Kind::Channel) {
            state.topics.emplace(record.channel_id, record.topic);
            return true;
          }
          if (record.kind != McapRecord::Kind::Message) {
            return true;
          }
          writer.SetRow(produced++);
          AppendMessageRow(state, record, writer);
          return produced < capacity;
        });
    state.next_offset = progress.next_offset;
    state.required_bytes = progress.required_bytes;
    state.finished = progress.finished;
  }
  return produced != entered;
}

bool LoadNextMessageChunk(const RecordsBindData& bind, MessagesState& state, McapRowWriter& writer,
                          idx_t& produced) {
  if (bind.summary->chunks.empty()) {
    return LoadMessageWindow(bind, state, writer, produced);
  }
  const auto capacity = writer.RowCapacity();
  bool loaded_any = false;
  while (produced < capacity) {
    if (!state.chunk_pending) {
      if (state.chunk_index >= bind.summary->chunks.size()) {
        return loaded_any;
      }
      const auto& chunk = bind.summary->chunks[state.chunk_index++];
      if (chunk.chunk_length == 0) {
        continue;
      }
      if (chunk.chunk_start_offset > bind.size ||
          chunk.chunk_length > bind.size - chunk.chunk_start_offset) {
        throw InvalidInputException(
            "mcap: a chunk at offset %llu with length %llu does not fit in the %llu-byte object",
            chunk.chunk_start_offset, chunk.chunk_length, bind.size);
      }
      state.pending_chunk =
          ReadMcapObjectRange(bind.location, chunk.chunk_start_offset, chunk.chunk_length);
      state.pending_chunk_offset = chunk.chunk_start_offset;
      state.pending_skip = 0;
      state.chunk_pending = true;
    }
    idx_t emitted_here = 0;
    idx_t seen = 0;
    VisitMcapChunkRecord(state.pending_chunk, state.pending_chunk_offset,
                         [&](const McapRecord& message) {
                           if (message.kind != McapRecord::Kind::Message) {
                             return;
                           }
                           if (seen++ < state.pending_skip) {
                             return;
                           }
                           if (produced >= capacity) {
                             return;
                           }
                           writer.SetRow(produced++);
                           AppendMessageRow(state, message, writer);
                           emitted_here++;
                         });
    loaded_any = loaded_any || emitted_here != 0;
    state.pending_skip += emitted_here;
    if (state.pending_skip < seen) {
      return loaded_any;
    }
    state.pending_chunk.clear();
    state.pending_chunk_offset = 0;
    state.pending_skip = 0;
    state.chunk_pending = false;
  }
  return loaded_any;
}

void MessagesScan([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                  DataChunk& output) {
  const auto& bind = input.bind_data->Cast<RecordsBindData>();
  auto& state = input.global_state->Cast<MessagesState>();
  McapRowWriter writer(output);
  idx_t produced = 0;
  while (produced < writer.RowCapacity() && LoadNextMessageChunk(bind, state, writer, produced)) {
  }
  writer.Finish(produced);
}

}

void RegisterMcapRecordFunctions(ExtensionLoader& loader) {
  loader.RegisterFunction(TableFunction("mcap_schemas", {duckdb::LogicalType::VARCHAR}, SchemasScan,
                                        SchemasBind, InitRows));
  loader.RegisterFunction(TableFunction("mcap_channels", {duckdb::LogicalType::VARCHAR},
                                        ChannelsScan, ChannelsBind, InitRows));
  loader.RegisterFunction(TableFunction("mcap_messages", {duckdb::LogicalType::VARCHAR},
                                        MessagesScan, MessagesBind, InitMessages));
}

}
