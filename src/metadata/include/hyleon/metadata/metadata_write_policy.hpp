#pragma once

#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hyleon::metadata {

enum class WriteOp : uint8_t { Create, Drop, Purge, Update };

struct WriteExpectation {
  WriteOp op = WriteOp::Create;
  std::string_view object;
  std::string_view name;
  bool absent_is_done = false;

  WriteExpectation() = default;
  WriteExpectation(WriteOp operation, std::string_view kind, std::string_view what);
  WriteExpectation(WriteOp operation, std::string_view kind, std::string_view what, bool absent);
};

struct WriteFailure {
  std::string message;
  bool retryable = false;
};

std::optional<WriteFailure> DescribeWriteFailure(WriteResult result,
                                                 const WriteExpectation& expectation);

void RequireChanged(WriteResult result, const WriteExpectation& expectation);

void RequireNothing(WriteResult result);

bool ChangedOrUnchanged(WriteResult result);

bool ChangedOrRevived(WriteResult result);

}
