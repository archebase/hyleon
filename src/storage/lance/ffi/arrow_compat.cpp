#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"

#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/common/text/ascii_case.hpp"

#include <cmath>
#include <cstddef>
#include <utility>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::ffi {

namespace {

struct CoercionRule {
  struct Buffers {
    const void* src;
    void* dst;
  };

  bool (*matches)(const char* format);
  const char* coerced_format;
  size_t src_element_size;
  size_t coerced_element_size;
  void (*convert)(Buffers buffers, int64_t count);
};

inline float HalfToFloat(uint16_t h) {
  uint32_t const sign = static_cast<uint32_t>(h) >> 15U & 0x1U;
  uint32_t const exponent = static_cast<uint32_t>(h) >> 10U & 0x1FU;
  uint32_t mantissa = static_cast<uint32_t>(h) & 0x3FFU;
  uint32_t bits = 0;

  if (exponent == 0) {
    if (mantissa == 0) {
      bits = sign << 31U;
    } else {
      int e = 1;
      while ((mantissa & 0x400U) == 0) {
        mantissa <<= 1U;
        e--;
      }
      mantissa &= 0x3FFU;
      auto const float_exp = static_cast<uint32_t>(e + (127 - 15));
      bits = (sign << 31U) | (float_exp << 23U) | (mantissa << 13U);
    }
  } else if (exponent == 0x1FU) {
    bits = (sign << 31U) | 0x7F800000U | (mantissa << 13U);
  } else {
    uint32_t const float_exp = exponent + (127U - 15U);
    bits = (sign << 31U) | (float_exp << 23U) | (mantissa << 13U);
  }

  float out = NAN;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

bool MatchesFloat16(const char* format) {
  return format != nullptr && std::string_view(format) == "e";
}

void ConvertFloat16ToFloat32(CoercionRule::Buffers buffers, int64_t count) {
  const std::span<const uint16_t> in(static_cast<const uint16_t*>(buffers.src),
                                     static_cast<size_t>(count));
  const std::span<float> out(static_cast<float*>(buffers.dst), static_cast<size_t>(count));
  for (size_t i = 0; i < in.size(); i++) {
    out[i] = HalfToFloat(in[i]);
  }
}

constexpr const char* kFloat32FormatLiteral = "f";

const std::array<CoercionRule, 1> kRules = {{
    {MatchesFloat16, kFloat32FormatLiteral, sizeof(uint16_t), sizeof(float),
     ConvertFloat16ToFloat32},
}};

const CoercionRule* FindRule(const char* format) {
  for (const auto& rule : kRules) {
    if (rule.matches(format)) {
      return &rule;
    }
  }
  return nullptr;
}

bool SchemaNeedsCoercion(const ArrowSchema* schema) {
  if (schema == nullptr) {
    return false;
  }
  if (FindRule(schema->format) != nullptr) {
    return true;
  }
  const std::span<ArrowSchema* const> children(schema->children,
                                               static_cast<size_t>(schema->n_children));
  for (const auto* child : children) {
    if (SchemaNeedsCoercion(child)) {
      return true;
    }
  }
  return SchemaNeedsCoercion(schema->dictionary);
}

struct ArrayOverride {
  struct Entry {
    ArrowArray* array;
    const void* original_buffer;
    std::vector<std::byte> new_buffer;
  };
  std::vector<Entry> entries;
  void (*original_release)(ArrowArray*) = nullptr;
  void* original_private_data = nullptr;
};

void ArrayReleaseWrapper(ArrowArray* array) {
  if ((array == nullptr) || (array->private_data == nullptr)) {
    return;
  }
  std::unique_ptr<ArrayOverride> state(static_cast<ArrayOverride*>(array->private_data));
  for (auto& e : state->entries) {
    const std::span<const void*> buffers(e.array->buffers, static_cast<size_t>(e.array->n_buffers));
    buffers[1] = e.original_buffer;
  }
  auto* original_release = state->original_release;
  array->release = original_release;
  array->private_data = state->original_private_data;
  state.reset();
  if (original_release != nullptr) {
    original_release(array);
  }
}

void CoerceArrayRecursive(const ArrowSchema* schema, ArrowArray* array, ArrayOverride& state) {
  if ((schema == nullptr) || (array == nullptr)) {
    return;
  }
  if (const auto* rule = FindRule(schema->format)) {
    const std::span<const void*> buffers(array->buffers, static_cast<size_t>(array->n_buffers));
    if (array->n_buffers >= 2 && array->buffers != nullptr && buffers[1] != nullptr) {
      int64_t const total = array->length + array->offset;
      if (total > 0) {
        size_t const out_bytes = static_cast<size_t>(total) * rule->coerced_element_size;
        std::vector<std::byte> new_buffer(out_bytes);
        rule->convert({buffers[1], new_buffer.data()}, total);
        state.entries.push_back(ArrayOverride::Entry{array, buffers[1], std::move(new_buffer)});
        buffers[1] = state.entries.back().new_buffer.data();
      }
    }
  }
  const std::span<ArrowSchema* const> schema_children(schema->children,
                                                      static_cast<size_t>(schema->n_children));
  const std::span<ArrowArray* const> array_children(array->children,
                                                    static_cast<size_t>(array->n_children));
  int64_t const n = std::min<int64_t>(schema->n_children, array->n_children);
  for (int64_t i = 0; i < n; i++) {
    CoerceArrayRecursive(schema_children[static_cast<size_t>(i)],
                         array_children[static_cast<size_t>(i)], state);
  }
  if ((schema->dictionary != nullptr) && (array->dictionary != nullptr)) {
    CoerceArrayRecursive(schema->dictionary, array->dictionary, state);
  }
}

struct SchemaOverride {
  struct Entry {
    ArrowSchema* schema;
    const char* original_format;
  };
  std::vector<Entry> entries;
  void (*original_release)(ArrowSchema*) = nullptr;
  void* original_private_data = nullptr;
};

void SchemaReleaseWrapper(ArrowSchema* schema) {
  if ((schema == nullptr) || (schema->private_data == nullptr)) {
    return;
  }
  std::unique_ptr<SchemaOverride> state(static_cast<SchemaOverride*>(schema->private_data));
  for (auto& e : state->entries) {
    e.schema->format = e.original_format;
  }
  auto* original_release = state->original_release;
  schema->release = original_release;
  schema->private_data = state->original_private_data;
  state.reset();
  if (original_release != nullptr) {
    original_release(schema);
  }
}

void CoerceSchemaRecursive(ArrowSchema* schema, SchemaOverride& state) {
  if (schema == nullptr) {
    return;
  }
  if (const auto* rule = FindRule(schema->format)) {
    SchemaOverride::Entry entry{};
    entry.schema = schema;
    entry.original_format = schema->format;
    state.entries.push_back(entry);
    schema->format = rule->coerced_format;
  }
  const std::span<ArrowSchema* const> children(schema->children,
                                               static_cast<size_t>(schema->n_children));
  for (auto* child : children) {
    CoerceSchemaRecursive(child, state);
  }
  CoerceSchemaRecursive(schema->dictionary, state);
}

}

std::vector<std::string> LanceCoerceArrowSchemaForDuckDB(ArrowSchema& schema) {
  std::vector<std::string> coerced_top_level;
  if ((schema.release == nullptr) || !SchemaNeedsCoercion(&schema)) {
    return coerced_top_level;
  }

  const std::span<ArrowSchema* const> schema_children(schema.children,
                                                      static_cast<size_t>(schema.n_children));
  for (auto* child : schema_children) {
    if ((child != nullptr) && SchemaNeedsCoercion(child) && (child->name != nullptr)) {
      coerced_top_level.emplace_back(child->name);
    }
  }

  auto state = std::make_unique<SchemaOverride>();
  state->original_release = schema.release;
  state->original_private_data = schema.private_data;
  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      CoerceSchemaRecursive(&schema, *state);
    } catch (...) {
      for (auto& e : state->entries) {
        e.schema->format = e.original_format;
      }
      throw;
    }
  });
  schema.private_data = state.release();
  schema.release = SchemaReleaseWrapper;
  return coerced_top_level;
}

std::vector<std::string> LanceCoerceArrowBatchColumns(ArrowArrayWrapper& chunk,
                                                      ArrowSchema& schema) {
  if ((chunk.arrow_array.release == nullptr) || !SchemaNeedsCoercion(&schema)) {
    return LanceCoerceArrowSchemaForDuckDB(schema);
  }
  auto state = std::make_unique<ArrayOverride>();
  state->original_release = chunk.arrow_array.release;
  state->original_private_data = chunk.arrow_array.private_data;
  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      CoerceArrayRecursive(&schema, &chunk.arrow_array, *state);
    } catch (...) {
      for (auto& e : state->entries) {
        const std::span<const void*> buffers(e.array->buffers,
                                             static_cast<size_t>(e.array->n_buffers));
        buffers[1] = e.original_buffer;
      }
      throw;
    }
  });
  chunk.arrow_array.private_data = state.release();
  chunk.arrow_array.release = ArrayReleaseWrapper;
  return LanceCoerceArrowSchemaForDuckDB(schema);
}

namespace {

void* RequireSchemaHandle(void* schema_handle, const string& schema_label,
                          const string& display_uri) {
  if (schema_handle == nullptr) {
    auto message = "Failed to get " + schema_label + " schema";
    if (!display_uri.empty()) {
      message += ": " + display_uri;
    }
    throw IOException(message + LanceFormatErrorSuffix());
  }
  return schema_handle;
}

void ExportArrowSchema(ClientContext& context, void* schema_handle, const string& schema_label,
                       LanceArrowSchemaOutput output, vector<LogicalType>& return_types,
                       vector<Identifier>& names) {
  std::memset(output.schema_root, 0, sizeof(*output.schema_root));
  if (lance_schema_to_arrow(schema_handle, output.schema_root) != 0) {
    lance_free_schema(schema_handle);
    throw IOException("Failed to export " + schema_label + " schema to Arrow C Data Interface" +
                      LanceFormatErrorSuffix());
  }
  lance_free_schema(schema_handle);
  if (output.coerce) {
    auto coerced_columns = LanceCoerceArrowSchemaForDuckDB(*output.schema_root);
    if (output.out_coerced_columns != nullptr) {
      *output.out_coerced_columns = std::move(coerced_columns);
    }
  }
  ArrowTableFunction::PopulateArrowTableSchema(context, *output.arrow_table, *output.schema_root);
  *output.column_names = output.arrow_table->GetNames();
  *output.column_types = output.arrow_table->GetTypes();
  LanceAssignNames(names, *output.column_names);
  return_types = *output.column_types;
}

}

void LanceLoadArrowSchema(ClientContext& context, void* schema_handle, const string& schema_label,
                          const string& display_uri, LanceArrowSchemaOutput output,
                          vector<LogicalType>& return_types, vector<Identifier>& names) {
  auto* required = RequireSchemaHandle(schema_handle, schema_label, display_uri);
  ExportArrowSchema(context, required, schema_label, output, return_types, names);
}

OwnedArrowArray::OwnedArrowArray(OwnedArrowArray&& other) noexcept
    : arrow_array(other.arrow_array) {
  other.arrow_array.release = nullptr;
}

OwnedArrowArray& OwnedArrowArray::operator=(OwnedArrowArray&& other) noexcept {
  if (this != &other) {
    if (arrow_array.release != nullptr) {
      arrow_array.release(&arrow_array);
    }
    arrow_array = other.arrow_array;
    other.arrow_array.release = nullptr;
  }
  return *this;
}

OwnedArrowArray::~OwnedArrowArray() {
  if (arrow_array.release != nullptr) {
    arrow_array.release(&arrow_array);
  }
}

OwnedArrowArray LanceChunkToArrowArray(ClientContext& context, DataChunk& chunk,
                                       const vector<LogicalType>& types) {
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  auto extension_type_cast =
      ArrowTypeExtensionData::GetExtensionTypes(*props.client_context, types);

  OwnedArrowArray owned;
  std::memset(&owned.arrow_array, 0, sizeof(owned.arrow_array));
  ArrowConverter::ToArrowArray(chunk, owned.get(), props, extension_type_cast);
  return owned;
}

namespace {

constexpr int32_t kLanceStreamNextBatch = LANCE_STATUS_DONE;
constexpr int32_t kLanceStreamNextEnd = LANCE_STATUS_EMPTY;
constexpr int32_t kLanceStreamNextError = LANCE_STATUS_FAILED;

constexpr int32_t kLanceStreamStatusUndocumented = -1001;

constexpr std::array<const char*, 2> kLanceFilterMarkers = {"filter", "predicate"};

constexpr std::array<const char*, 2> kLanceUnsupportedMarkers = {"not supported", "unsupported"};

LanceError ToLanceError(const LanceStreamCreateFailure& failure) {
  LanceError error;
  error.code = failure.code;
  error.message = failure.message;
  return error;
}

LanceError ToLanceError(const LanceStreamNextOutcome& outcome) {
  LanceError error;
  error.code = outcome.error_code;
  error.message = outcome.error_message;
  return error;
}

string DescribeStreamCreateFailure(const LanceStreamCreateFailure& failure) {
  return LanceErrorText(ToLanceError(failure)) + " (Lance error code " + to_string(failure.code) +
         ")";
}

string DescribeStreamNextFailure(const LanceStreamNextOutcome& outcome) {
  return LanceErrorText(ToLanceError(outcome)) + " (Lance error code " +
         to_string(outcome.error_code) + ")";
}

bool ContainsAnyMarker(const string& text, const std::span<const char* const> markers) {
  return std::ranges::any_of(markers, [&](const char* marker) {
    return ::hyleon::common::text::ContainsFold(text, marker);
  });
}

}

string LanceDescribeStreamCreateFailure(const LanceStreamCreateFailure& failure) {
  return DescribeStreamCreateFailure(failure);
}

string LanceDescribeStreamNextFailure(const LanceStreamNextOutcome& outcome) {
  return DescribeStreamNextFailure(outcome);
}

string LanceExecStreamCreateMessage(const string& failure) {
  return "Failed to create Lance exec stream: " + failure;
}

void ThrowLanceExecStreamCreateFailure(const string& failure) {
  throw IOException("%s", LanceExecStreamCreateMessage(failure));
}

LanceStreamNextOutcome LanceStreamOutcomeOfRawStatus(int32_t rc, void* batch) {
  LanceStreamNextOutcome outcome;
  switch (rc) {
    case kLanceStreamNextBatch:
      outcome.status =
          batch == nullptr ? LanceStreamNextStatus::ERROR : LanceStreamNextStatus::BATCH;
      outcome.batch = batch;
      if (batch == nullptr) {
        outcome.error_message = "the Lance stream reported a batch it did not deliver";
      }
      return outcome;
    case kLanceStreamNextEnd:
      outcome.status = batch == nullptr ? LanceStreamNextStatus::END : LanceStreamNextStatus::ERROR;
      if (batch != nullptr) {
        outcome.trailing_batches.push_back(batch);
        outcome.error_message = "the Lance stream reported the end of the stream with a batch";
      }
      return outcome;
    case kLanceStreamNextError: {
      outcome.status = LanceStreamNextStatus::ERROR;
      if (batch != nullptr) {
        outcome.trailing_batches.push_back(batch);
      }
      auto error = LanceConsumeLastError();
      outcome.error_code = error.code;
      outcome.error_message = LanceErrorText(error);
      outcome.error_raw_message = error.raw_message;
      return outcome;
    }
    default:
      outcome.status = LanceStreamNextStatus::ERROR;
      if (batch != nullptr) {
        outcome.trailing_batches.push_back(batch);
      }
      outcome.error_code = kLanceStreamStatusUndocumented;
      outcome.error_message = "the Lance stream returned an undocumented status " + to_string(rc);
      return outcome;
  }
}

LanceStreamNextOutcome LanceReadStreamNext(void* stream) {
  void* batch = nullptr;
  const auto rc = lance_stream_next(stream, &batch);
  return LanceStreamOutcomeOfRawStatus(rc, batch);
}

LanceStreamCreateResult LanceStreamCreateOutcomeOfRawHandle(
    void* stream, const LanceStreamCreateFailure& failure) {
  LanceStreamCreateResult result;
  result.stream = stream;
  if (stream == nullptr) {
    result.failure = failure;
  }
  return result;
}

LanceStreamCreateResult LanceCreateStreamChecked(void* stream) {
  LanceStreamCreateResult result;
  result.stream = stream;
  if (stream == nullptr) {
    auto error = LanceConsumeLastError();
    result.failure.code = error.code;
    result.failure.message = LanceErrorText(error);
    result.failure.raw_message = error.raw_message;
  }
  return result;
}

bool LanceIsFilterPushdownUnsupported(const LanceStreamCreateFailure& failure) {
  if (failure.code == LANCE_ERROR_FILTER_IR_REJECTED) {
    return true;
  }
  if (failure.raw_message.empty()) {
    return false;
  }
  return ContainsAnyMarker(failure.raw_message, kLanceFilterMarkers) &&
         ContainsAnyMarker(failure.raw_message, kLanceUnsupportedMarkers);
}

LanceFilterFallbackDecision LanceDecideFilterFallback(const LanceStreamCreateFailure& failure,
                                                      bool limit_offset_pushed_down,
                                                      bool filter_pushed_down) {
  LanceFilterFallbackDecision decision;
  if (limit_offset_pushed_down || filter_pushed_down) {
    return decision;
  }
  if (!LanceIsFilterPushdownUnsupported(failure)) {
    return decision;
  }
  decision.retry = true;
  decision.count_fallback = true;
  return decision;
}

string LanceJoinStreamCreateFailures(const LanceStreamCreateFailure& first,
                                     const LanceStreamCreateFailure& second) {
  return "first attempt: " + DescribeStreamCreateFailure(first) +
         "; retry without the pushed-down filter: " + DescribeStreamCreateFailure(second);
}

LanceStreamCreateFailure LanceCombineStreamCreateFailures(const LanceStreamCreateFailure& first,
                                                          const LanceStreamCreateFailure& second) {
  LanceStreamCreateFailure combined;
  combined.code = first.code;
  combined.message = LanceJoinStreamCreateFailures(first, second);
  combined.raw_message = first.raw_message.empty() ? second.raw_message : first.raw_message;
  return combined;
}

bool LanceNextStreamBatchToArrowChunk(void*& stream, OwnedArrowBatch& out_batch) {
  const auto outcome = LanceReadStreamNext(stream);
  if (outcome.IsEnd()) {
    lance_close_stream(stream);
    stream = nullptr;
    return false;
  }
  if (outcome.IsError()) {
    lance_close_stream(stream);
    stream = nullptr;
    throw IOException("Failed to read next Lance RecordBatch: " +
                      DescribeStreamNextFailure(outcome));
  }

  auto* batch = outcome.batch;
  auto chunk = make_shared_ptr<ArrowArrayWrapper>();
  std::memset(&chunk->arrow_array, 0, sizeof(chunk->arrow_array));
  std::memset(&out_batch.schema.arrow_schema, 0, sizeof(out_batch.schema.arrow_schema));

  if (lance_batch_to_arrow(batch, &chunk->arrow_array, &out_batch.schema.arrow_schema) != 0) {
    lance_free_batch(batch);
    lance_close_stream(stream);
    stream = nullptr;
    throw IOException("Failed to export Lance RecordBatch to Arrow C Data Interface" +
                      LanceFormatErrorSuffix());
  }
  lance_free_batch(batch);

  out_batch.chunk = std::move(chunk);
  return true;
}

}
