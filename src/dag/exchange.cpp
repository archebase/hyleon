#include "hyleon/dag/exchange.hpp"

#include <arrow/flight/protocol/Flight.grpc.pb.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

namespace hyleon::dag {
namespace {

namespace fl = arrow::flight::protocol;

std::string TicketKey(const std::string& serialized_ticket) {
  v1::ExchangeTicket ticket;
  if (ticket.ParseFromString(serialized_ticket)) {
    return ticket.exchange_id() + "|" + ticket.writer_task_id() + "|" +
           std::to_string(ticket.reader_index()) + "|" + std::to_string(ticket.lease_epoch());
  }
  return serialized_ticket;
}

struct StoredStream {
  std::vector<std::string> chunks;
  std::chrono::steady_clock::time_point expires_at;
};

class FlightServiceImpl final : public fl::FlightService::Service {
public:
  explicit FlightServiceImpl(std::string advertise_host) : advertise_host_(std::move(advertise_host)) {}

  void Publish(const std::string& key, std::vector<std::string> chunks, uint32_t lease_seconds) {
    const std::lock_guard lock(mutex_);
    CleanupLocked();
    StoredStream stream;
    stream.chunks = std::move(chunks);
    stream.expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(lease_seconds);
    streams_[key] = std::move(stream);
  }

  grpc::Status GetFlightInfo(grpc::ServerContext* context, const fl::FlightDescriptor* request,
                             fl::FlightInfo* response) override {
    (void)context;
    (void)request;
    response->set_ordered(true);
    return grpc::Status::OK;
  }

  grpc::Status DoGet(grpc::ServerContext* context, const fl::Ticket* request,
                     grpc::ServerWriter<fl::FlightData>* writer) override {
    (void)context;
    std::string key = TicketKey(request->ticket());
    StoredStream stream;
    {
      const std::lock_guard lock(mutex_);
      CleanupLocked();
      auto iter = streams_.find(key);
      if (iter == streams_.end()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "exchange ticket not found or expired");
      }
      stream = iter->second;
    }
    for (const std::string& chunk : stream.chunks) {
      fl::FlightData data;
      data.set_app_metadata("hyleon-dag-exchange");
      data.set_data_body(chunk);
      if (!writer->Write(data)) {
        return grpc::Status(grpc::StatusCode::CANCELLED, "exchange client closed stream");
      }
    }
    return grpc::Status::OK;
  }

private:
  void CleanupLocked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto iter = streams_.begin(); iter != streams_.end();) {
      if (iter->second.expires_at <= now) {
        iter = streams_.erase(iter);
      } else {
        ++iter;
      }
    }
  }

  std::string advertise_host_;
  std::mutex mutex_;
  std::map<std::string, StoredStream> streams_;
};

}

struct ExchangeServer::Impl {
  explicit Impl(std::string host) : advertise_host(std::move(host)) {}

  std::string advertise_host;
  std::unique_ptr<FlightServiceImpl> service;
  std::unique_ptr<grpc::Server> server;
  uint32_t port = 0;
};

ExchangeServer::ExchangeServer(std::string advertise_host)
    : impl_(std::make_unique<Impl>(std::move(advertise_host))) {}

ExchangeServer::~ExchangeServer() {
  Stop();
}

void ExchangeServer::Start() {
  if (impl_->server) {
    return;
  }
  impl_->service = std::make_unique<FlightServiceImpl>(impl_->advertise_host);
  int selected_port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("0.0.0.0:0", grpc::InsecureServerCredentials(), &selected_port);
  builder.RegisterService(impl_->service.get());
  impl_->server = builder.BuildAndStart();
  if (!impl_->server || selected_port <= 0) {
    throw std::runtime_error("could not start exchange gRPC server");
  }
  impl_->port = static_cast<uint32_t>(selected_port);
}

void ExchangeServer::Stop() {
  if (impl_->server) {
    impl_->server->Shutdown();
    impl_->server.reset();
  }
  impl_->service.reset();
}

uint32_t ExchangeServer::Port() const {
  return impl_->port;
}

const std::string& ExchangeServer::AdvertiseHost() const {
  return impl_->advertise_host;
}

void ExchangeServer::Publish(const std::string& ticket_key, std::vector<std::string> chunks,
                             uint32_t lease_seconds) {
  if (!impl_->service) {
    throw std::runtime_error("exchange server is not running");
  }
  impl_->service->Publish(ticket_key, std::move(chunks), lease_seconds);
}

v1::ExchangeTicket MakeExchangeTicket(const std::string& exchange_id,
                                      const std::string& writer_task_id, uint32_t reader_index,
                                      uint64_t lease_epoch) {
  v1::ExchangeTicket ticket;
  ticket.set_exchange_id(exchange_id);
  ticket.set_writer_task_id(writer_task_id);
  ticket.set_reader_index(reader_index);
  ticket.set_lease_epoch(lease_epoch);
  return ticket;
}

std::string SerializeExchangeTicket(const v1::ExchangeTicket& ticket) {
  std::string output;
  if (!ticket.SerializeToString(&output)) {
    throw std::runtime_error("could not serialize exchange ticket");
  }
  return output;
}

v1::ExchangeEndpoint PublishExchange(ExchangeServer& server, const std::string& exchange_id,
                                     const std::string& writer_task_id, uint32_t attempt,
                                     uint64_t lease_epoch, std::vector<std::string> chunks,
                                     uint32_t lease_seconds) {
  const v1::ExchangeTicket ticket = MakeExchangeTicket(exchange_id, writer_task_id, 0, lease_epoch);
  const std::string serialized = SerializeExchangeTicket(ticket);
  server.Publish(TicketKey(serialized), std::move(chunks), lease_seconds);
  v1::ExchangeEndpoint endpoint;
  endpoint.set_exchange_id(exchange_id);
  endpoint.set_writer_task_id(writer_task_id);
  endpoint.set_host(server.AdvertiseHost());
  endpoint.set_port(server.Port());
  *endpoint.mutable_ticket() = ticket;
  endpoint.set_attempt(attempt);
  endpoint.set_lease_epoch(lease_epoch);
  return endpoint;
}

ExchangePullResult PullExchange(const v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms) {
  ExchangePullResult result;
  if (endpoint.host().empty() || endpoint.port() == 0) {
    result.error = "exchange endpoint has no host/port";
    return result;
  }
  const std::string target = endpoint.host() + ":" + std::to_string(endpoint.port());
  std::shared_ptr<grpc::Channel> channel =
      grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
  auto stub = fl::FlightService::NewStub(channel);
  std::string serialized;
  if (!endpoint.ticket().SerializeToString(&serialized)) {
    result.error = "could not serialize exchange ticket";
    return result;
  }
  const auto deadline = std::chrono::system_clock::now() + std::chrono::milliseconds(timeout_ms);
  const auto start = std::chrono::steady_clock::now();
  while (true) {
    grpc::ClientContext context;
    context.set_deadline(deadline);
    fl::Ticket request;
    request.set_ticket(serialized);
    auto reader = stub->DoGet(&context, request);
    fl::FlightData data;
    std::vector<std::string> chunks;
    while (reader->Read(&data)) {
      chunks.push_back(data.data_body());
    }
    const grpc::Status status = reader->Finish();
    if (status.ok()) {
      result.ok = true;
      result.chunks = std::move(chunks);
      return result;
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (elapsed >= std::chrono::milliseconds(timeout_ms)) {
      result.error = "exchange pull failed for " + target + ": " + status.error_message();
      return result;
    }
    if (status.error_code() != grpc::StatusCode::UNAVAILABLE &&
        status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED &&
        status.error_code() != grpc::StatusCode::NOT_FOUND) {
      result.error = "exchange pull failed for " + target + ": " + status.error_message();
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace hyleon::dag
