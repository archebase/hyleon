#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "hyleon/dag/v1/plan.pb.h"

namespace hyleon::dag {

class ExchangeServer {
public:
  explicit ExchangeServer(std::string advertise_host);
  ~ExchangeServer();
  ExchangeServer(const ExchangeServer&) = delete;
  ExchangeServer& operator=(const ExchangeServer&) = delete;

  void Start();
  void Stop();
  [[nodiscard]] uint32_t Port() const;
  [[nodiscard]] const std::string& AdvertiseHost() const;

  // Registers an in-memory exchange stream. Ticket key is the serialized
  // ExchangeTicket bytes (hex-safe binary string). The stream remains readable
  // until lease_seconds elapses or Stop() is called.
  void Publish(const std::string& ticket_key, std::vector<std::string> chunks, uint32_t lease_seconds);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct ExchangePullResult {
  bool ok = false;
  std::vector<std::string> chunks;
  std::string error;
};

v1::ExchangeTicket MakeExchangeTicket(const std::string& exchange_id,
                                      const std::string& writer_task_id, uint32_t reader_index,
                                      uint64_t lease_epoch);
std::string SerializeExchangeTicket(const v1::ExchangeTicket& ticket);
v1::ExchangeEndpoint PublishExchange(ExchangeServer& server, const std::string& exchange_id,
                                     const std::string& writer_task_id, uint32_t attempt,
                                     uint64_t lease_epoch, std::vector<std::string> chunks,
                                     uint32_t lease_seconds = 600);
ExchangePullResult PullExchange(const v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms = 30000);

}  // namespace hyleon::dag
