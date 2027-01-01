#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_storage.hpp"

namespace hyleon::sql {

using hyleon::storage::LanceObjectLocation;

struct McapRecord;

std::string ReadMcapObject(const LanceObjectLocation& location);

std::string ReadMcapObjectRange(const LanceObjectLocation& location, uint64_t offset,
                                uint64_t length);

uint64_t McapObjectSize(const LanceObjectLocation& location);

inline constexpr uint64_t kMcapRecordWindowBytes = 1ULL << 20U;

void VisitMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                            const std::function<bool(const McapRecord&)>& visit);

void VisitMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                            const std::function<bool(const McapRecord&)>& visit,
                            const std::function<void(uint64_t, uint64_t)>& on_chunk);

}
