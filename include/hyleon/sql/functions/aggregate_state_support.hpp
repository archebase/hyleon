#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <span>
#include <utility>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "hyleon/types/hyleon_types.hpp"

namespace hyleon::sql {

using duckdb::AggregateInputData;
using duckdb::AggregateStateInput;
using duckdb::ArenaAllocator;
using duckdb::child_list_t;
using duckdb::data_ptr_t;
using duckdb::FlatVector;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::LogicalType;
using duckdb::Value;
using duckdb::Vector;
using hyleon::types::AggregateField;

template <size_t FIELD_COUNT>
LogicalType AggregateStructType(const std::array<AggregateField, FIELD_COUNT>& fields) {
  child_list_t<LogicalType> children;
  children.reserve(FIELD_COUNT);
  for (idx_t index = 0; index < FIELD_COUNT; index++) {
    const auto& field = fields.at(static_cast<size_t>(index));
    children.emplace_back(field.name, LogicalType(field.type));
  }
  return LogicalType::STRUCT(std::move(children));
}

template <size_t FIELD_COUNT>
Value AggregateStructValue(const std::array<AggregateField, FIELD_COUNT>& fields,
                           std::initializer_list<Value> values) {
  if (values.size() != FIELD_COUNT) {
    throw InternalException("aggregate struct declares %llu fields but builds %llu values",
                            FIELD_COUNT, values.size());
  }
  child_list_t<Value> children;
  children.reserve(FIELD_COUNT);
  idx_t index = 0;
  for (const auto& value : values) {
    const auto& field = fields.at(static_cast<size_t>(index));
    if (value.type().id() != field.type) {
      throw InternalException("aggregate struct field %s declares type %d but builds type %d",
                              field.name, static_cast<int>(field.type),
                              static_cast<int>(value.type().id()));
    }
    children.emplace_back(field.name, value);
    index++;
  }
  return Value::STRUCT(std::move(children));
}

template <class STATE>
idx_t AggregateStateSize([[maybe_unused]] AggregateStateInput& input) {
  return sizeof(STATE);
}

template <class STATE>
void AggregateStateInit([[maybe_unused]] AggregateStateInput& input, data_ptr_t* states,
                        idx_t count) {
  std::span<data_ptr_t const> const state_range(states, count);
  for (idx_t index = 0; index < count; index++) {
    std::memset(state_range[index], 0, sizeof(STATE));
  }
}

template <class ELEMENT>
void AggregateAppendElement(ELEMENT*& items, idx_t& count, idx_t& capacity, const ELEMENT& item,
                            ArenaAllocator& allocator) {
  if (count == capacity) {
    const idx_t grown_capacity = capacity == 0 ? 32 : capacity * 2;
    auto* grown =
        std::bit_cast<ELEMENT*>(allocator.AllocateAligned(sizeof(ELEMENT) * grown_capacity));
    if (count > 0) {
      std::memcpy(grown, items, sizeof(ELEMENT) * count);
    }
    items = grown;
    capacity = grown_capacity;
  }
  std::span<ELEMENT> const item_range(items, capacity);
  item_range[count++] = item;
}

template <class STATE>
std::span<STATE* const> AggregateStates(Vector& state_vector, idx_t count) {
  return std::span<STATE* const>(FlatVector::GetData<STATE*>(state_vector), count);
}

template <class STATE, class ITEM>
void AppendAggregateValue(STATE& state, ITEM* STATE::*buffer, const ITEM& value,
                          AggregateInputData& input) {
  AggregateAppendElement(state.*buffer, state.count, state.capacity, value, input.allocator);
}

template <class ELEMENT>
void CopyItems(const ELEMENT* source, idx_t count, ELEMENT*& target, idx_t& target_count,
               idx_t& target_capacity, ArenaAllocator& allocator) {
  std::span<const ELEMENT> const sources(source, count);
  for (idx_t index = 0; index < count; index++) {
    AggregateAppendElement(target, target_count, target_capacity, sources[index], allocator);
  }
}

template <class STATE>
void CaptureParameter(STATE& state, const hyleon::types::DoubleColumnReader& input, idx_t row) {
  if (state.parameter_set || input.IsNull(row)) {
    return;
  }
  state.parameter = input.Get(row);
  state.parameter_set = true;
}

template <class STATE>
void CaptureParameter(STATE& state, const STATE& source) {
  if (state.parameter_set || !source.parameter_set) {
    return;
  }
  state.parameter = source.parameter;
  state.parameter_set = true;
}

template <class STATE>
void CaptureWindow(STATE& state, const hyleon::types::BigIntColumnReader& start_input,
                   const hyleon::types::BigIntColumnReader& end_input, idx_t row) {
  if (state.window_set || start_input.IsNull(row) || end_input.IsNull(row)) {
    return;
  }
  state.window_start = start_input.Get(row);
  state.window_end = end_input.Get(row);
  state.window_set = true;
}

template <class STATE>
void CaptureWindow(STATE& state, const STATE& source) {
  if (state.window_set || !source.window_set) {
    return;
  }
  state.window_start = source.window_start;
  state.window_end = source.window_end;
  state.window_set = true;
}

struct AdoptNothing {
  template <class STATE>
  void operator()([[maybe_unused]] const STATE& source, [[maybe_unused]] STATE& state) const {}
};

struct AdoptParameter {
  template <class STATE>
  void operator()(const STATE& source, STATE& target) const {
    CaptureParameter(target, source);
  }
};

struct AdoptWindow {
  template <class STATE>
  void operator()(const STATE& source, STATE& target) const {
    CaptureWindow(target, source);
  }
};

template <class STATE, class ITEM, class ADOPT = AdoptNothing>
void CombineState(Vector& source, Vector& target, AggregateInputData& input, idx_t count,
                  ITEM* STATE::*items, const ADOPT& adopt = ADOPT{}) {
  std::span<STATE* const> const sources(FlatVector::GetData<STATE*>(source), count);
  std::span<STATE* const> const targets(FlatVector::GetData<STATE*>(target), count);
  for (idx_t row = 0; row < count; row++) {
    const auto& source_state = *sources[row];
    auto& target_state = *targets[row];
    adopt(source_state, target_state);
    CopyItems(source_state.*items, source_state.count, target_state.*items, target_state.count,
              target_state.capacity, input.allocator);
  }
}

}
