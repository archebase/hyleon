#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/media/frame_rate.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_pushdown.hpp"
#include "hyleon/sql/functions/mcap_time.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/types/hyleon_types.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::Expression;
using duckdb::FunctionData;
using duckdb::InvalidInputException;
using duckdb::LogicalGet;
using duckdb::make_uniq;
using duckdb::TableFilterSet;
using duckdb::TableFunction;
using duckdb::TableFunctionBindInput;
using duckdb::TableFunctionData;
using duckdb::TableFunctionInitInput;
using duckdb::TableFunctionInput;
using duckdb::unique_ptr;
using duckdb::Value;
using duckdb::vector;
using hyleon::storage::LanceObjectLocation;
using hyleon::types::BlobValue;

inline int64_t CheckedNs(uint64_t nanos) {
  if (nanos > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    throw InvalidInputException(
        "mcap: a timestamp of %llu ns is beyond %lld, the largest value a BIGINT column carries",
        nanos, std::numeric_limits<int64_t>::max());
  }
  return static_cast<int64_t>(nanos);
}

inline int32_t CheckedInt32(uint32_t value, const char* what, const std::string& topic) {
  if (value > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
    throw InvalidInputException(
        "mcap: %s on topic \"%s\" is %u, beyond %d, the largest value an INTEGER column carries",
        what, topic, value, std::numeric_limits<int32_t>::max());
  }
  return static_cast<int32_t>(value);
}

inline Value TimeOf(uint64_t nanos) {
  return Value::BIGINT(CheckedNs(nanos));
}

inline Value TimeOf(const std::optional<uint64_t>& nanos) {
  if (!nanos.has_value()) {
    return Value();
  }
  return TimeOf(*nanos);
}

inline Value BlobOf(const std::string& bytes) {
  return BlobValue(bytes);
}

inline vector<Value> DoublesOf(const double* values, idx_t count) {
  std::span<const double> const value_span(values, static_cast<size_t>(count));
  vector<Value> children;
  children.reserve(count);
  for (idx_t index = 0; index < count; index++) {
    children.push_back(Value::DOUBLE(value_span[index]));
  }
  return children;
}

template <class READER>
class McapReaderSource : public TableFunctionData {
public:
  template <class... ARGS>
  READER& EnsureReader(ARGS&&... args) const {
    const std::lock_guard<std::mutex> guard(lock);
    return Create(*this, std::forward<ARGS>(args)...);
  }

  template <class... ARGS>
  std::unique_lock<std::mutex> LockedReader(ARGS&&... args) const {
    std::unique_lock<std::mutex> guard(lock);
    Create(*this, std::forward<ARGS>(args)...);
    return guard;
  }

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }

  LanceObjectLocation location;
  std::shared_ptr<const McapSummary> summary;
  TimeWindow window;
  mutable std::unique_ptr<READER> reader;
  mutable std::mutex lock;

private:
  template <class... ARGS>
  static READER& Create(const McapReaderSource& source, ARGS&&... args) {
    if (!source.reader) {
      source.reader =
          make_uniq<READER>(source.location, source.summary, std::forward<ARGS>(args)...);
    }
    return *source.reader;
  }
};

template <class SOURCE, idx_t TIME_COLUMN>
void TimeWindowPushdown([[maybe_unused]] ClientContext& context, LogicalGet& get,
                        FunctionData* bind_data, vector<unique_ptr<Expression>>& filters) {
  ExtractTimeWindow(get, filters, TIME_COLUMN, bind_data->Cast<SOURCE>().window);
}

McapTopic TopicOf(const McapChannelSummary& channel);

LanceObjectLocation ResolveEpisodeLocation(ClientContext& context, TableFunctionBindInput& input,
                                           const char* function, bool configure_chunk_cache);

std::shared_ptr<const McapSummary> OpenEpisodeSummary(const LanceObjectLocation& location);

}
