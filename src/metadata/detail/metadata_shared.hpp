#pragma once

#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>

namespace hyleon::metadata {

class MetadataStatementCountsBucket {
public:
  void AddStatements(int64_t count);
  void AddPrepares(int64_t count);
  void AddReuse(int64_t count);
  void Clear();
  [[nodiscard]] MetadataStatementCounts Read() const;

private:
  int64_t statements_ = 0;
  int64_t prepares_ = 0;
  int64_t reuse_ = 0;
};

void NoteStatementPrepared();
void NoteStatementExecuted(bool reused);

}
