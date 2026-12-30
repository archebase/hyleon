#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

struct McapTimeWindow {
  uint64_t start_ns = 0;
  uint64_t end_ns = 0;
};

class McapChunkWindows {
public:
  struct Slice {
    uint64_t window_offset = 0;
    uint64_t window_length = 0;
    uint64_t position = 0;
    uint64_t length = 0;
  };

  static McapChunkWindows Build(const std::vector<McapChunkSummary>& chunks,
                                const std::function<bool(const McapChunkSummary&)>& needed);

  static bool ChunkStartsBefore(const McapChunkSummary& chunk, uint64_t start_ns);

  static bool ChunkInWindow(const McapChunkSummary& chunk, McapTimeWindow window);

  bool Locate(const McapChunkSummary& chunk, Slice& slice) const;

private:
  std::vector<std::pair<uint64_t, uint64_t>> windows_;
};

class McapChunkWindowCursor {
public:
  struct Chunk {
    const McapChunkSummary* summary = nullptr;
    std::string_view bytes;
    uint64_t file_offset = 0;
  };

  McapChunkWindowCursor(LanceObjectLocation location, std::shared_ptr<const McapSummary> summary,
                        std::function<bool(const McapChunkSummary&)> accepted,
                        McapTimeWindow window);

  bool Next(Chunk& out);

  [[nodiscard]] uint64_t WindowReads() const {
    return window_reads_;
  }

private:
  LanceObjectLocation location_;
  std::shared_ptr<const McapSummary> summary_;
  std::function<bool(const McapChunkSummary&)> accepted_;
  McapTimeWindow window_;
  McapChunkWindows windows_;
  uint64_t window_offset_ = UINT64_MAX;
  std::shared_ptr<const std::string> window_bytes_;
  uint64_t window_reads_ = 0;
  uint64_t chunk_index_ = 0;
};

}
