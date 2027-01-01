#include "hyleon/sql/functions/mcap_source.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <string>

#include "duckdb/common/exception.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/storage/lance_storage.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;

namespace hyleon::sql {

namespace {

[[noreturn]] void ThrowUnreadable(const LanceObjectLocation& location,
                                  const std::exception& error) {
  throw InvalidInputException("cannot read the episode at \"%s\": %s", location.uri, error.what());
}

}

std::string ReadMcapObject(const LanceObjectLocation& location) {
  try {
    return hyleon::storage::ReadLanceObject(location);
  } catch (const IOException& error) {
    ThrowUnreadable(location, error);
  }
}

std::string ReadMcapObjectRange(const LanceObjectLocation& location, uint64_t offset,
                                uint64_t length) {
  try {
    return hyleon::storage::ReadLanceObjectRange(location, offset, length);
  } catch (const IOException& error) {
    ThrowUnreadable(location, error);
  }
}

uint64_t McapObjectSize(const LanceObjectLocation& location) {
  try {
    return hyleon::storage::LanceObjectSize(location);
  } catch (const IOException& error) {
    ThrowUnreadable(location, error);
  }
}

void VisitMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                            const std::function<bool(const McapRecord&)>& visit,
                            const std::function<void(uint64_t, uint64_t)>& on_chunk) {
  uint64_t next_offset = 0;
  uint64_t required_bytes = 0;
  do {
    auto length = required_bytes > kMcapRecordWindowBytes ? required_bytes : kMcapRecordWindowBytes;
    length = std::min(length, object_size - next_offset);
    const auto window = ReadMcapObjectRange(location, next_offset, length);
    bool stopped = false;
    const auto progress = VisitMcapRecordWindow(
        window, next_offset, object_size,
        [&](const McapRecord& record) {
          stopped = !visit(record);
          return !stopped;
        },
        on_chunk);
    if (stopped || progress.finished) {
      return;
    }
    next_offset = progress.next_offset;
    required_bytes = progress.required_bytes;
  } while (next_offset < object_size);
}

void VisitMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                            const std::function<bool(const McapRecord&)>& visit) {
  VisitMcapObjectRecords(location, object_size, visit, {});
}

}
