#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "hyleon/dag/exchange.hpp"

namespace hyleon::server {

// Worker-side Arrow Flight service. It owns the gRPC server and implements
// ExchangeRuntime for DAG operators (ExchangeWriter / ExchangeReader).
class ExchangeServer final : public hyleon::dag::ExchangeRuntime {
public:
  explicit ExchangeServer(std::string advertise_host);
  ~ExchangeServer() override;
  ExchangeServer(const ExchangeServer&) = delete;
  ExchangeServer& operator=(const ExchangeServer&) = delete;

  void Start();
  void Stop();
  [[nodiscard]] uint32_t Port() const;
  [[nodiscard]] const std::string& AdvertiseHost() const;

  bool Publish(const std::string& exchange_id, const std::string& writer_task_id,
               uint32_t attempt, uint64_t lease_epoch,
               const std::vector<hyleon::dag::ArrowIpcBatch>& batches, uint32_t lease_seconds,
               hyleon::dag::v1::ExchangeEndpoint& out_endpoint, std::string& error) override;

  bool Pull(const hyleon::dag::v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms,
            std::vector<hyleon::dag::ArrowIpcBatch>& out_batches, std::string& error) override;

  // Direct publish helper used by tests and server-side instrumentation.
  void PublishRaw(const std::string& ticket_key,
                  std::vector<hyleon::dag::ArrowIpcBatch> batches, uint32_t lease_seconds);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hyleon::server
