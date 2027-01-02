#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "hyleon/dag/v1/plan.pb.h"

namespace hyleon::dag {

// One Arrow IPC record batch carried by the Flight data plane. The schema is
// the Arrow IPC Schema message stored in FlightInfo.schema; data_header and
// data_body are the FlightData fields for one RecordBatch message.
struct ArrowIpcBatch {
  std::string schema;
  std::string data_header;
  std::string data_body;
  int64_t num_rows = 0;

  [[nodiscard]] int64_t NumBytes() const {
    return static_cast<int64_t>(schema.size() + data_header.size() + data_body.size());
  }
};

// Data-plane interface implemented by the server-side Exchange service. DAG
// operators depend only on this interface, not on gRPC or Flight protobufs.
class ExchangeRuntime {
public:
  virtual ~ExchangeRuntime() = default;

  virtual bool Publish(const std::string& exchange_id, const std::string& writer_task_id,
                       uint32_t attempt, uint64_t lease_epoch,
                       const std::vector<ArrowIpcBatch>& batches, uint32_t lease_seconds,
                       v1::ExchangeEndpoint& out_endpoint, std::string& error) = 0;

  virtual bool Pull(const v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms,
                    std::vector<ArrowIpcBatch>& out_batches, std::string& error) = 0;
};

}  // namespace hyleon::dag
