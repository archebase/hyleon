#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

namespace {

constexpr uint64_t kMergeGap = 4ULL * 1024ULL * 1024ULL;

}

McapChunkWindows McapChunkWindows::Build(
    const std::vector<McapChunkSummary>& chunks,
    const std::function<bool(const McapChunkSummary&)>& needed) {
  McapChunkWindows windows;
  std::vector<const McapChunkSummary*> selected;
  uint64_t selected_bytes = 0;
  for (const auto& chunk : chunks) {
    if (chunk.chunk_length == 0 || !needed(chunk)) {
      continue;
    }
    if (chunk.chunk_length > std::numeric_limits<uint64_t>::max() - selected_bytes) {
      throw InvalidInputException(
          "mcap: the chunk lengths this read needs do not fit in %llu bytes",
          std::numeric_limits<uint64_t>::max());
    }
    selected_bytes += chunk.chunk_length;
    selected.push_back(&chunk);
  }
  std::stable_sort(selected.begin(), selected.end(),
                   [](const McapChunkSummary* left, const McapChunkSummary* right) {
                     return left->chunk_start_offset < right->chunk_start_offset;
                   });
  for (const auto* chunk : selected) {
    const auto start = chunk->chunk_start_offset;
    if (chunk->chunk_length > std::numeric_limits<uint64_t>::max() - start) {
      throw InvalidInputException(
          "mcap: a chunk at offset %llu with length %llu overflows the 64-bit offset space", start,
          chunk->chunk_length);
    }
    const auto end = start + chunk->chunk_length;
    if (!windows.windows_.empty()) {
      auto& last = windows.windows_.back();
      if (start <= last.second || start - last.second <= kMergeGap) {
        last.second = std::max(last.second, end);
        continue;
      }
    }
    windows.windows_.emplace_back(start, end);
  }
  return windows;
}

bool McapChunkWindows::ChunkStartsBefore(const McapChunkSummary& chunk, uint64_t start_ns) {
  return start_ns != 0 && chunk.message_end_time != 0 && chunk.message_end_time < start_ns;
}

bool McapChunkWindows::ChunkInWindow(const McapChunkSummary& chunk, McapTimeWindow window) {
  if (ChunkStartsBefore(chunk, window.start_ns)) {
    return false;
  }
  if (window.end_ns != 0 && chunk.message_start_time > window.end_ns) {
    return false;
  }
  return true;
}

bool McapChunkWindows::Locate(const McapChunkSummary& chunk, Slice& slice) const {
  if (windows_.empty()) {
    return false;
  }
  const auto after =
      std::upper_bound(windows_.begin(), windows_.end(), chunk.chunk_start_offset,
                       [](uint64_t offset, const std::pair<uint64_t, uint64_t>& window) {
                         return offset < window.first;
                       });
  if (after == windows_.begin()) {
    return false;
  }
  const auto covering = std::prev(after);
  if (covering->second < covering->first) {
    return false;
  }
  const auto position = chunk.chunk_start_offset - covering->first;
  const auto window_length = covering->second - covering->first;
  if (position > window_length || chunk.chunk_length > window_length - position) {
    return false;
  }
  slice.window_offset = covering->first;
  slice.window_length = window_length;
  slice.position = position;
  slice.length = chunk.chunk_length;
  return true;
}

McapChunkWindowCursor::McapChunkWindowCursor(LanceObjectLocation location,
                                             std::shared_ptr<const McapSummary> summary,
                                             std::function<bool(const McapChunkSummary&)> accepted,
                                             McapTimeWindow window)
    : location_(std::move(location)),
      summary_(std::move(summary)),
      accepted_(std::move(accepted)),
      window_(window),
      windows_(McapChunkWindows::Build(summary_->chunks, [this](const McapChunkSummary& chunk) {
        return accepted_(chunk) && McapChunkWindows::ChunkInWindow(chunk, window_);
      })) {}

bool McapChunkWindowCursor::Next(Chunk& out) {
  while (chunk_index_ < summary_->chunks.size()) {
    const auto& chunk = summary_->chunks[chunk_index_++];
    if (!accepted_(chunk) || !McapChunkWindows::ChunkInWindow(chunk, window_)) {
      continue;
    }
    McapChunkWindows::Slice slice;
    if (!windows_.Locate(chunk, slice)) {
      continue;
    }
    if (window_offset_ != slice.window_offset) {
      window_bytes_ = ChunkCache::Get().Read(location_, slice.window_offset, slice.window_length);
      window_offset_ = slice.window_offset;
      window_reads_++;
    }
    if (slice.position + slice.length > window_bytes_->size()) {
      continue;
    }
    out.summary = &chunk;
    out.bytes = std::string_view(*window_bytes_).substr(slice.position, slice.length);
    out.file_offset = slice.window_offset + slice.position;
    return true;
  }
  return false;
}

}
