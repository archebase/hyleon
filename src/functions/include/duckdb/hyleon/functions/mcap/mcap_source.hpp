#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

struct McapRecord;

std::string ReadMcapObject(const LanceObjectLocation& location);

std::string ReadMcapObjectRange(const LanceObjectLocation& location, uint64_t offset,
                                uint64_t length);

uint64_t McapObjectSize(const LanceObjectLocation& location);

inline constexpr uint64_t kMcapRecordWindowBytes = 1ULL << 20U;

void VisitMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                            const std::function<bool(const McapRecord&)>& visit);

}
