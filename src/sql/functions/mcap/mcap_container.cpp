#include "hyleon/sql/functions/mcap_container.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
#include "hyleon/media/zstd_codec.hpp"
#include "hyleon/sql/functions/mcap_format.hpp"
#include "hyleon/sql/functions/mcap_payload_reader.hpp"
#include "hyleon/sql/functions/mcap_source.hpp"

using namespace ::duckdb;
using namespace hyleon::media;
using namespace ::hyleon::common;

namespace hyleon::sql {
namespace {

constexpr uint32_t kLZ4FrameMagic = 0x184D2204U;
constexpr uint32_t kLZ4UncompressedBlock = 0x80000000U;
constexpr uint32_t kLZ4BlockSizeMask = 0x7FFFFFFFU;
constexpr size_t kLZ4MinMatch = 4;

struct Lz4Window {
  size_t start = 0;
  size_t limit = 0;
};

void DecodeLz4Block(std::string_view source, std::string& out, const Lz4Window& window) {
  size_t pos = 0;
  while (pos < source.size()) {
    const unsigned token = static_cast<uint8_t>(source[pos++]);
    size_t literals = token >> 4U;
    if (literals == 15) {
      unsigned extra = 0;
      do {
        if (pos >= source.size()) {
          throw InvalidInputException("lz4: truncated literal length");
        }
        extra = static_cast<uint8_t>(source[pos++]);
        literals += extra;
      } while (extra == 255);
    }
    if (literals > source.size() - pos) {
      throw InvalidInputException("lz4: literal run of %zu bytes overflows the block", literals);
    }
    if (literals > window.limit - out.size()) {
      throw InvalidInputException("lz4: chunk expands past the declared %zu bytes", window.limit);
    }
    out.append(source.data() + pos, literals);
    pos += literals;
    if (pos == source.size()) {
      break;
    }
    if (source.size() - pos < 2) {
      throw InvalidInputException("lz4: truncated match offset");
    }
    const auto offset = static_cast<size_t>(ReadU16At(source.data(), pos));
    pos += 2;
    if (offset == 0 || offset > out.size() - window.start) {
      throw InvalidInputException("lz4: match offset %zu points outside the decoded data", offset);
    }
    size_t length = token & 0x0fU;
    if (length == 15) {
      unsigned extra = 0;
      do {
        if (pos >= source.size()) {
          throw InvalidInputException("lz4: truncated match length");
        }
        extra = static_cast<uint8_t>(source[pos++]);
        length += extra;
      } while (extra == 255);
    }
    length += kLZ4MinMatch;
    if (length > window.limit - out.size()) {
      throw InvalidInputException("lz4: chunk expands past the declared %zu bytes", window.limit);
    }
    const size_t match = out.size() - offset;
    for (size_t index = 0; index < length; index++) {
      out.push_back(out[match + index]);
    }
  }
}

void DecodeLz4Frame(std::string_view source, size_t& pos, std::string& out, size_t limit) {
  const auto window_start = out.size();
  if (pos + 7 > source.size()) {
    throw InvalidInputException("lz4: truncated frame header");
  }
  const unsigned flags = static_cast<uint8_t>(source[pos]);
  if (((flags >> 6U) & 0x03U) != 1) {
    throw InvalidInputException("lz4: unsupported frame version %u", (flags >> 6U) & 0x03U);
  }
  const bool with_block_checksum = ((flags >> 4U) & 0x01U) != 0;
  const bool with_content_size = ((flags >> 3U) & 0x01U) != 0;
  const bool with_content_checksum = ((flags >> 2U) & 0x01U) != 0;
  const bool with_dict_id = (flags & 0x01U) != 0;
  constexpr size_t kFrameDescriptorBytes = 3;
  constexpr size_t kContentSizeBytes = 8;
  constexpr size_t kDictIdBytes = 4;
  size_t description_size = kFrameDescriptorBytes;
  if (with_content_size) {
    description_size += kContentSizeBytes;
  }
  if (with_dict_id) {
    description_size += kDictIdBytes;
  }
  if (pos + description_size > source.size()) {
    throw InvalidInputException("lz4: truncated frame descriptor");
  }
  uint64_t declared_content_size = 0;
  if (with_content_size) {
    declared_content_size = ReadU64(source, pos + 2);
    if (declared_content_size > limit - window_start) {
      throw InvalidInputException(
          "lz4: frame declares %llu bytes of content past the %zu bytes the chunk declares",
          declared_content_size, limit);
    }
  }
  pos += description_size;
  const auto block_checksum_size = with_block_checksum ? size_t{4} : size_t{0};
  while (pos + 4 <= source.size()) {
    const uint32_t block_size = ReadU32(source, pos);
    pos += 4;
    if (block_size == 0) {
      if (with_content_checksum) {
        if (pos + 4 > source.size()) {
          throw InvalidInputException("lz4: truncated content checksum");
        }
        pos += 4;
      }
      const auto produced = out.size() - window_start;
      if (with_content_size && produced != declared_content_size) {
        throw InvalidInputException("lz4: frame produced %zu bytes, but its header declares %llu",
                                    produced, declared_content_size);
      }
      return;
    }
    const bool uncompressed = (block_size & kLZ4UncompressedBlock) != 0;
    const size_t size = block_size & kLZ4BlockSizeMask;
    const auto remaining = source.size() - pos;
    if (size > remaining || remaining - size < block_checksum_size) {
      throw InvalidInputException("lz4: truncated block of %zu bytes", size);
    }
    if (uncompressed) {
      hyleon::media::CheckDecodedBytes(size, limit - out.size(),
                                       "lz4: chunk expands past the declared size");
      out.append(source.data() + pos, size);
    } else {
      DecodeLz4Block(source.substr(pos, size), out, {.start = window_start, .limit = limit});
    }
    pos += size + block_checksum_size;
  }
  throw InvalidInputException("lz4: frame ends without an end mark");
}

void DecompressLz4(std::string_view source, size_t uncompressed_size, std::string& out) {
  size_t pos = 0;
  while (pos < source.size()) {
    if (source.size() - pos < 4) {
      throw InvalidInputException("lz4: truncated frame magic");
    }
    const uint32_t magic = ReadU32(source, pos);
    if (magic != kLZ4FrameMagic) {
      throw InvalidInputException("lz4: expected frame magic 0x184D2204, found 0x%08x", magic);
    }
    pos += 4;
    DecodeLz4Frame(source, pos, out, uncompressed_size);
  }
}

std::string DecompressChunk(std::string_view compression, std::string_view compressed,
                            uint64_t uncompressed_size) {
  return hyleon::media::GuardFailedAllocation("mcap: cannot decompress the chunk", [&] {
    if (compression.empty()) {
      if (compressed.size() != uncompressed_size) {
        throw InvalidInputException("mcap: uncompressed chunk carries %zu bytes, expected %llu",
                                    compressed.size(), uncompressed_size);
      }
      return std::string(compressed);
    }
    if (uncompressed_size == 0) {
      throw InvalidInputException("mcap: chunk declares no uncompressed size");
    }
    const auto declared = static_cast<size_t>(uncompressed_size);
    if (compression == "zstd") {
      return ZstdDecompressStream(compressed, declared, "mcap zstd chunk");
    }
    if (compression == "lz4") {
      std::string records;
      DecompressLz4(compressed, declared, records);
      if (records.size() != uncompressed_size) {
        throw InvalidInputException("mcap: lz4 chunk produced %zu bytes, expected %llu",
                                    records.size(), uncompressed_size);
      }
      return records;
    }
    throw InvalidInputException("mcap: unsupported chunk compression \"%.*s\"",
                                static_cast<int>(compression.size()), compression.data());
  });
}

std::string_view DecodeChunk(std::string_view compression, std::string_view compressed,
                             uint64_t uncompressed_size, std::string& owned) {
  if (compression.empty()) {
    if (compressed.size() != uncompressed_size) {
      throw InvalidInputException("mcap: uncompressed chunk carries %zu bytes, expected %llu",
                                  compressed.size(), uncompressed_size);
    }
    return compressed;
  }
  owned = DecompressChunk(compression, compressed, uncompressed_size);
  return owned;
}

struct RecordWalk {
  uint64_t next_offset = 0;
  uint64_t required_bytes = 0;
  bool finished = false;
};

struct RecordWalkParams {
  uint64_t base_offset = 0;
  uint64_t file_size = 0;
  uint64_t chunk_offset = 0;
  int depth = 0;
  bool leading_magic = false;
};

RecordWalk WalkRecords(std::string_view data, const RecordWalkParams& params,
                       const std::function<bool(McapRecord&)>& visit,
                       const std::function<void(uint64_t, uint64_t)>& on_chunk = {});

struct ChunkPayloadView {
  uint64_t message_start_time = 0;
  uint64_t message_end_time = 0;
  uint64_t uncompressed_size = 0;
  uint32_t uncompressed_crc = 0;
  std::string_view compression;
  std::string_view compressed;
};

ChunkPayloadView ParseChunkPayload(std::string_view payload) {
  McapPayloadReader cursor(payload);
  ChunkPayloadView fields;
  fields.message_start_time = cursor.U64();
  fields.message_end_time = cursor.U64();
  fields.uncompressed_size = cursor.U64();
  fields.uncompressed_crc = cursor.U32();
  fields.compression = cursor.String();
  const auto records_size = cursor.U64();
  fields.compressed = cursor.Take(static_cast<size_t>(records_size));
  if (fields.message_end_time < fields.message_start_time) {
    throw InvalidInputException("mcap: chunk time range is inverted (%llu..%llu)",
                                fields.message_start_time, fields.message_end_time);
  }
  return fields;
}

std::string_view DecodeChunkPayload(const ChunkPayloadView& fields, std::string& owned) {
  auto records =
      DecodeChunk(fields.compression, fields.compressed, fields.uncompressed_size, owned);
  if (fields.uncompressed_crc != 0 && Crc32(records) != fields.uncompressed_crc) {
    throw InvalidInputException("mcap: chunk CRC-32 mismatch (recorded %08x, computed %08x)",
                                fields.uncompressed_crc, Crc32(records));
  }
  return records;
}

bool VisitChunk(std::string_view payload, int depth, const std::function<bool(McapRecord&)>& visit,
                uint64_t chunk_offset) {
  const auto fields = ParseChunkPayload(payload);
  std::string decoded;
  const auto records = DecodeChunkPayload(fields, decoded);
  return WalkRecords(
             records,
             {.file_size = records.size(), .chunk_offset = chunk_offset, .depth = depth + 1}, visit)
      .finished;
}

struct McapRecordPosition {
  uint64_t byte_offset = 0;
  uint64_t chunk_offset = 0;
};

bool VisitMessage(std::string_view payload, const McapRecordPosition& position,
                  const std::function<bool(McapRecord&)>& visit) {
  McapPayloadReader cursor(payload);
  McapRecord record;
  record.kind = McapRecord::Kind::Message;
  record.byte_offset = position.byte_offset;
  record.chunk_offset = position.chunk_offset;
  record.channel_id = cursor.U16();
  record.sequence = cursor.U32();
  record.log_time_ns = cursor.U64();
  record.publish_time_ns = cursor.U64();
  record.payload = cursor.Rest();
  return visit(record);
}

bool VisitSchema(std::string_view payload, const McapRecordPosition& position,
                 const std::function<bool(McapRecord&)>& visit) {
  McapPayloadReader cursor(payload);
  McapRecord record;
  record.kind = McapRecord::Kind::Schema;
  record.byte_offset = position.byte_offset;
  record.chunk_offset = position.chunk_offset;
  record.schema_id = cursor.U16();
  record.name = cursor.String();
  record.schema_encoding = cursor.String();
  record.schema_data = cursor.Take(cursor.U32());
  return visit(record);
}

bool VisitChannel(std::string_view payload, const McapRecordPosition& position,
                  const std::function<bool(McapRecord&)>& visit) {
  McapPayloadReader cursor(payload);
  McapRecord record;
  record.kind = McapRecord::Kind::Channel;
  record.byte_offset = position.byte_offset;
  record.chunk_offset = position.chunk_offset;
  record.channel_id = cursor.U16();
  record.schema_id = cursor.U16();
  record.topic = cursor.String();
  record.message_encoding = cursor.String();
  record.metadata = ReadMcapStringMap(cursor);
  return visit(record);
}

bool VisitHeader(std::string_view payload, const McapRecordPosition& position,
                 const std::function<bool(McapRecord&)>& visit) {
  McapPayloadReader cursor(payload);
  McapRecord record;
  record.kind = McapRecord::Kind::Header;
  record.byte_offset = position.byte_offset;
  record.chunk_offset = position.chunk_offset;
  record.profile = cursor.String();
  record.library = cursor.String();
  return visit(record);
}

bool VisitStatistics(std::string_view payload, const McapRecordPosition& position,
                     const std::function<bool(McapRecord&)>& visit) {
  McapPayloadReader cursor(payload);
  McapRecord record;
  record.kind = McapRecord::Kind::Statistics;
  record.byte_offset = position.byte_offset;
  record.chunk_offset = position.chunk_offset;
  record.message_count = cursor.U64();
  return visit(record);
}

RecordWalk WalkRecords(std::string_view data, const RecordWalkParams& params,
                       const std::function<bool(McapRecord&)>& visit,
                       const std::function<void(uint64_t, uint64_t)>& on_chunk) {
  const auto base_offset = params.base_offset;
  const auto file_size = params.file_size;
  const auto chunk_offset = params.chunk_offset;
  const auto depth = params.depth;
  const auto leading_magic = params.leading_magic;
  if (depth > 1) {
    throw InvalidInputException("mcap: chunks nest, which MCAP does not allow");
  }
  const auto file_end = base_offset + data.size() >= file_size;
  size_t pos = 0;
  if (leading_magic) {
    if (data.size() < kMcapMagicBytes) {
      if (!file_end) {
        return RecordWalk{base_offset, kMcapMagicBytes, false};
      }
      throw InvalidInputException("mcap: file does not start with the MCAP magic");
    }
    if (!HasPrefix(data, std::string_view(kMcapMagic.data(), kMcapMagicBytes))) {
      throw InvalidInputException("mcap: file does not start with the MCAP magic");
    }
    pos = kMcapMagicBytes;
  }
  while (pos < data.size()) {
    McapRecordPrefix prefix;
    if (!TryReadMcapRecordPrefix(data, pos, prefix)) {
      if (file_end && depth == 0 && data.size() - pos == kMcapMagicBytes &&
          HasPrefix(data.substr(pos), std::string_view(kMcapMagic.data(), kMcapMagicBytes))) {
        return RecordWalk{base_offset + data.size(), 0, true};
      }
      if (!file_end) {
        return RecordWalk{base_offset + pos, kMcapRecordPrefixBytes, false};
      }
      throw InvalidInputException("mcap: %zu trailing bytes cannot hold a record header",
                                  data.size() - pos);
    }
    const auto opcode = prefix.opcode;
    const uint64_t length = prefix.length;
    const auto record_start = static_cast<uint64_t>(pos);
    const auto position = McapRecordPosition{base_offset + record_start, chunk_offset};
    pos += kMcapRecordPrefixBytes;
    if (length > data.size() - pos) {
      const auto payload_offset = base_offset + pos;
      if (length > file_size - payload_offset) {
        throw InvalidInputException("mcap: record 0x%02x claims %llu bytes, %llu remain", opcode,
                                    length, file_size - payload_offset);
      }
      return RecordWalk{base_offset + record_start, kMcapRecordPrefixBytes + length, false};
    }
    const auto payload = data.substr(pos, static_cast<size_t>(length));
    pos += static_cast<size_t>(length);

    bool keep_going = true;
    switch (opcode) {
      case kMcapOpHeader:
        keep_going = VisitHeader(payload, position, visit);
        break;
      case kMcapOpSchema:
        keep_going = VisitSchema(payload, position, visit);
        break;
      case kMcapOpChannel:
        keep_going = VisitChannel(payload, position, visit);
        break;
      case kMcapOpMessage:
        keep_going = VisitMessage(payload, position, visit);
        break;
      case kMcapOpChunk:
        if (on_chunk) {
          on_chunk(base_offset + record_start,
                   static_cast<uint64_t>(kMcapRecordPrefixBytes) + length);
        }
        keep_going = VisitChunk(payload, depth, visit, base_offset + record_start);
        break;
      case kMcapOpStatistics:
        keep_going = VisitStatistics(payload, position, visit);
        break;
      default:
        break;
    }
    if (!keep_going) {
      return RecordWalk{base_offset + pos, 0, false};
    }
  }
  return RecordWalk{base_offset + data.size(), 0, file_end};
}

void VisitRecords(std::string_view data, int depth, const std::function<void(McapRecord&)>& visit,
                  uint64_t chunk_offset) {
  WalkRecords(data,
              {.file_size = data.size(),
               .chunk_offset = chunk_offset,
               .depth = depth,
               .leading_magic = depth == 0},
              [&](McapRecord& record) {
                visit(record);
                return true;
              },
              {});
}

}

namespace {

void VisitSummaryRecords(std::string_view summary,
                         const std::function<void(uint8_t, std::string_view)>& visit) {
  size_t pos = 0;
  for (;;) {
    McapRecordPrefix prefix;
    if (!TryReadMcapRecordPrefix(summary, pos, prefix)) {
      break;
    }
    const auto opcode = prefix.opcode;
    pos += kMcapRecordPrefixBytes;
    if (prefix.length > summary.size() - pos) {
      throw InvalidInputException("mcap: summary record 0x%02x claims %llu bytes, %zu remain",
                                  opcode, prefix.length, summary.size() - pos);
    }
    visit(opcode, summary.substr(pos, static_cast<size_t>(prefix.length)));
    pos += static_cast<size_t>(prefix.length);
  }
  if (pos != summary.size()) {
    throw InvalidInputException("mcap: %zu trailing bytes cannot hold a summary record header",
                                summary.size() - pos);
  }
}

void ReadSummaryHeader(std::string_view header, McapSummary& result) {
  if (header.size() > kMcapMagicBytes + kMcapRecordPrefixBytes &&
      static_cast<uint8_t>(header[kMcapMagicBytes]) == kMcapOpHeader) {
    McapPayloadReader cursor(header.substr(kMcapMagicBytes + kMcapRecordPrefixBytes));
    result.profile = std::string(cursor.String());
    result.library = std::string(cursor.String());
  }
}

void ReadSummaryRecord(uint8_t opcode, std::string_view payload, McapSummary& result,
                       std::map<uint16_t, std::string>& schema_names,
                       std::map<uint16_t, uint64_t>& channel_counts) {
  McapPayloadReader cursor(payload);
  try {
    switch (opcode) {
      case kMcapOpSchema: {
        McapSchemaRecord schema;
        schema.schema_id = cursor.U16();
        schema.name = std::string(cursor.String());
        schema.encoding = std::string(cursor.String());
        schema.data = std::string(cursor.Take(cursor.U32()));
        schema_names[schema.schema_id] = schema.name;
        result.schemas.push_back(std::move(schema));
        break;
      }
      case kMcapOpChannel: {
        McapChannelSummary channel;
        channel.channel_id = cursor.U16();
        channel.schema_id = cursor.U16();
        channel.topic = std::string(cursor.String());
        channel.message_encoding = std::string(cursor.String());
        try {
          channel.metadata = ReadMcapStringMap(cursor);
        } catch (const std::exception& error) {
          HyleonRethrowIfFatal(error, ::hyleon::common::FailureGranularity::Row);
          channel.metadata.clear();
        }
        result.channels.push_back(std::move(channel));
        break;
      }
      case kMcapOpChunkIndex: {
        McapChunkSummary chunk;
        chunk.message_start_time = cursor.U64();
        chunk.message_end_time = cursor.U64();
        chunk.chunk_start_offset = cursor.U64();
        chunk.chunk_length = cursor.U64();
        chunk.message_index_offsets = ReadMcapChannelU64Map(cursor);
        chunk.channels.reserve(chunk.message_index_offsets.size());
        for (const auto& entry : chunk.message_index_offsets) {
          chunk.channels.push_back(entry.first);
        }
        chunk.message_index_length = cursor.U64();
        chunk.compression = std::string(cursor.String());
        cursor.U64();
        cursor.U64();
        result.chunks.push_back(std::move(chunk));
        break;
      }
      case kMcapOpAttachmentIndex:
        result.attachment_count++;
        break;
      case kMcapOpMetadataIndex:
        result.metadata_count++;
        break;
      case kMcapOpStatistics: {
        result.message_count = cursor.U64();
        cursor.U16();
        cursor.U32();
        result.attachment_count = cursor.U32();
        result.metadata_count = cursor.U32();
        cursor.U32();
        result.start_time_ns = cursor.U64();
        result.end_time_ns = cursor.U64();
        for (const auto& entry : ReadMcapChannelU64Map(cursor)) {
          channel_counts[entry.first] = entry.second;
        }
        break;
      }
      default:
        break;
    }
  } catch (const std::exception& error) {
    HyleonRethrowIfFatal(error, ::hyleon::common::FailureGranularity::Row);
    throw InvalidInputException("mcap: summary record 0x%02x is malformed: %s", opcode,
                                error.what());
  }
}

void ApplyChannelCounts(McapSummary& result, const std::map<uint16_t, std::string>& schema_names,
                        const std::map<uint16_t, uint64_t>& channel_counts) {
  for (auto& channel : result.channels) {
    const auto name = schema_names.find(channel.schema_id);
    if (name != schema_names.end()) {
      channel.schema_name = name->second;
    }
    const auto count = channel_counts.find(channel.channel_id);
    if (count != channel_counts.end()) {
      channel.message_count = count->second;
    }
  }
}

void RequireChunksFit(const std::vector<McapChunkSummary>& chunks, uint64_t object_size) {
  for (const auto& chunk : chunks) {
    if (chunk.chunk_start_offset > object_size ||
        chunk.chunk_length > object_size - chunk.chunk_start_offset) {
      throw InvalidInputException(
          "mcap: a chunk index points at offset %llu with length %llu, which does not fit in the "
          "%llu-byte object",
          chunk.chunk_start_offset, chunk.chunk_length, object_size);
    }
    if (chunk.message_index_offsets.empty() || chunk.message_index_length == 0) {
      continue;
    }
    auto first = chunk.message_index_offsets.front().second;
    for (const auto& offset : chunk.message_index_offsets) {
      first = std::min(first, offset.second);
    }
    if (first > object_size || chunk.message_index_length > object_size - first) {
      throw InvalidInputException(
          "mcap: a chunk index message index points at offset %llu with length %llu, which does "
          "not fit in the %llu-byte object",
          first, chunk.message_index_length, object_size);
    }
  }
}

}

McapFooter ReadMcapFooter(std::string_view tail) {
  constexpr size_t kTail = kMcapFooterAndMagicBytes;
  if (tail.size() < kTail) {
    throw InvalidInputException("mcap: the object is too short to carry a footer");
  }
  const auto record = tail.substr(tail.size() - kTail);
  if (static_cast<uint8_t>(record[0]) != kMcapOpFooter) {
    throw InvalidInputException("mcap: the object does not end with a footer record");
  }
  McapPayloadReader cursor(record.substr(kMcapRecordPrefixBytes));
  McapFooter footer;
  footer.summary_start = cursor.U64();
  footer.summary_offset_start = cursor.U64();
  return footer;
}

McapSummary ReadMcapSummary(const McapSummaryViews& views) {
  McapSummary result;
  result.has_summary = true;
  ReadSummaryHeader(views.header, result);

  std::map<uint16_t, std::string> schema_names;
  std::map<uint16_t, uint64_t> channel_counts;
  VisitSummaryRecords(views.summary, [&](uint8_t opcode, std::string_view payload) {
    ReadSummaryRecord(opcode, payload, result, schema_names, channel_counts);
  });

  ApplyChannelCounts(result, schema_names, channel_counts);
  RequireChunksFit(result.chunks, views.object_size);
  std::stable_sort(result.chunks.begin(), result.chunks.end(),
                   [](const McapChunkSummary& left, const McapChunkSummary& right) {
                     return left.chunk_start_offset < right.chunk_start_offset;
                   });
  return result;
}

void RequireWritableContainer(const McapSummary& summary, const std::string& where) {
  if (summary.attachment_count != 0 || summary.metadata_count != 0) {
    throw InvalidInputException(
        "mcap: %s carries %u attachment and %u metadata record(s), which this importer cannot "
        "write back; import a container that carries none, or keep those records elsewhere",
        where, summary.attachment_count, summary.metadata_count);
  }
}

std::vector<uint64_t> ReadMcapMessageIndex(std::string_view index, uint16_t expected_channel_id) {
  std::vector<uint64_t> log_times;
  size_t pos = 0;
  while (pos < index.size()) {
    McapRecordPrefix prefix;
    if (!TryReadMcapRecordPrefix(index, pos, prefix)) {
      throw InvalidInputException(
          "mcap: a message index record header needs %zu bytes but %zu remain",
          kMcapRecordPrefixBytes, index.size() - pos);
    }
    const auto opcode = prefix.opcode;
    pos += kMcapRecordPrefixBytes;
    if (prefix.length > index.size() - pos) {
      throw InvalidInputException(
          "mcap: a message index record 0x%02x claims %llu payload bytes but %llu remain", opcode,
          prefix.length, index.size() - pos);
    }
    const auto payload = index.substr(pos, static_cast<size_t>(prefix.length));
    pos += static_cast<size_t>(prefix.length);
    if (opcode != kMcapOpMessageIndex) {
      continue;
    }
    McapPayloadReader cursor(payload);
    if (cursor.U16() != expected_channel_id) {
      continue;
    }
    const auto records_length = cursor.U32();
    if (records_length % 16 != 0) {
      throw InvalidInputException(
          "mcap: the message index of channel %u holds %u bytes of entries, which is not a whole "
          "number of 16-byte entries",
          expected_channel_id, records_length);
    }
    if (records_length > cursor.Remaining()) {
      throw InvalidInputException(
          "mcap: the message index of channel %u claims %u bytes of entries but its record carries "
          "%llu",
          expected_channel_id, records_length, cursor.Remaining());
    }
    const auto records = cursor.Take(records_length);
    McapPayloadReader entries(records);
    while (entries.Remaining() >= 16) {
      log_times.push_back(entries.U64());
      entries.U64();
    }
    return log_times;
  }
  return log_times;
}

void IndexDataSection(const LanceObjectLocation& location, uint64_t object_size,
                      McapSummary& summary) {
  std::map<uint16_t, std::string> names;
  std::map<uint16_t, std::string> encodings;
  std::map<uint16_t, std::string> datas;
  std::set<uint16_t> existing_schema_ids;
  for (const auto& schema : summary.schemas) {
    existing_schema_ids.insert(schema.schema_id);
    names.emplace(schema.schema_id, schema.name);
    encodings.emplace(schema.schema_id, schema.encoding);
    datas.emplace(schema.schema_id, schema.data);
  }
  std::set<uint16_t> channel_ids;
  for (const auto& channel : summary.channels) {
    channel_ids.insert(channel.channel_id);
  }
  std::set<uint64_t> chunk_offsets;
  for (const auto& chunk : summary.chunks) {
    chunk_offsets.insert(chunk.chunk_start_offset);
  }
  VisitMcapObjectRecords(
      location, object_size,
      [&](const McapRecord& record) {
        if (record.kind == McapRecord::Kind::Schema) {
          if (names.find(record.schema_id) == names.end()) {
            names.emplace(record.schema_id, std::string(record.name));
            encodings.emplace(record.schema_id, std::string(record.schema_encoding));
            datas.emplace(record.schema_id, std::string(record.schema_data));
          }
          return true;
        }
        if (record.kind != McapRecord::Kind::Channel ||
            !channel_ids.insert(record.channel_id).second) {
          return true;
        }
        McapChannelSummary channel;
        channel.channel_id = record.channel_id;
        channel.schema_id = record.schema_id;
        channel.topic = std::string(record.topic);
        channel.message_encoding = std::string(record.message_encoding);
        channel.metadata = record.metadata;
        summary.channels.push_back(std::move(channel));
        return true;
      },
      [&](uint64_t chunk_start_offset, uint64_t chunk_length) {
        if (!chunk_offsets.insert(chunk_start_offset).second) {
          return;
        }
        McapChunkSummary chunk;
        chunk.chunk_start_offset = chunk_start_offset;
        chunk.chunk_length = chunk_length;
        summary.chunks.push_back(std::move(chunk));
      });
  for (auto& channel : summary.channels) {
    const auto name = names.find(channel.schema_id);
    if (name != names.end()) {
      channel.schema_name = name->second;
    }
  }
  for (const auto& schema : names) {
    if (existing_schema_ids.find(schema.first) != existing_schema_ids.end()) {
      continue;
    }
    McapSchemaRecord record;
    record.schema_id = schema.first;
    record.name = schema.second;
    record.encoding = encodings[schema.first];
    record.data = datas[schema.first];
    summary.schemas.push_back(std::move(record));
  }
}

void VisitMcapChunkRecord(std::string_view record, uint64_t chunk_file_offset,
                          const std::function<void(const McapRecord&)>& visit) {
  McapChunkCursor cursor;
  OpenMcapChunkCursor(record, chunk_file_offset, cursor);
  VisitMcapChunkCursor(cursor, [&](const McapRecord& visited) {
    visit(visited);
    return true;
  });
}

void OpenMcapChunkCursor(std::string_view record, uint64_t chunk_file_offset,
                         McapChunkCursor& cursor) {
  McapRecordPrefix prefix;
  if (!TryReadMcapRecordPrefix(record, 0, prefix) || prefix.opcode != kMcapOpChunk) {
    throw InvalidInputException("mcap: the bytes at a chunk offset are not a chunk record");
  }
  McapPayloadReader record_cursor(record.substr(kMcapRecordPrefixBytes));
  const auto payload = record_cursor.Take(static_cast<size_t>(prefix.length));
  const auto fields = ParseChunkPayload(payload);
  std::string decoded;
  const auto records = DecodeChunkPayload(fields, decoded);
  if (fields.compression.empty()) {
    cursor.records.assign(records.data(), records.size());
  } else {
    cursor.records = std::move(decoded);
  }
  cursor.chunk_file_offset = chunk_file_offset;
  cursor.next_offset = 0;
  cursor.finished = false;
}

void VisitMcapChunkCursor(McapChunkCursor& cursor,
                          const std::function<bool(const McapRecord&)>& visit) {
  if (cursor.finished) {
    return;
  }
  const auto data =
      std::string_view(cursor.records).substr(static_cast<size_t>(cursor.next_offset));
  const auto walk = WalkRecords(data,
                                {.base_offset = cursor.next_offset,
                                 .file_size = cursor.records.size(),
                                 .chunk_offset = cursor.chunk_file_offset,
                                 .depth = 1},
                                [&](McapRecord& record) { return visit(record); });
  cursor.next_offset = walk.next_offset;
  cursor.finished = walk.finished;
}

void VisitMcapRecords(std::string_view file, const std::function<void(const McapRecord&)>& visit) {
  const auto mutable_visit = [&](McapRecord& visited) {
    visit(visited);
    return true;
  };
  VisitRecords(file, 0, mutable_visit, 0);
}

McapRecordWindow VisitMcapRecordWindow(std::string_view window, uint64_t window_offset,
                                       uint64_t file_size,
                                       const std::function<bool(const McapRecord&)>& visit,
                                       const std::function<void(uint64_t, uint64_t)>& on_chunk) {
  const auto walk = WalkRecords(
      window,
      {.base_offset = window_offset, .file_size = file_size, .leading_magic = window_offset == 0},
      [&](McapRecord& visited) { return visit(visited); }, on_chunk);
  McapRecordWindow result;
  result.next_offset = walk.next_offset;
  result.required_bytes = walk.required_bytes;
  result.finished = walk.finished;
  return result;
}

}
