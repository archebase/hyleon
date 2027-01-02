#include "hyleon/server/exchange_service.hpp"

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

namespace hyleon::server {
namespace {

namespace fl = arrow::flight::protocol;

std::string TicketKey(const std::string& serialized_ticket) {
  hyleon::dag::v1::ExchangeTicket ticket;
  if (ticket.ParseFromString(serialized_ticket)) {
    return ticket.exchange_id() + "|" + ticket.writer_task_id() + "|" +
           std::to_string(ticket.reader_index()) + "|" + std::to_string(ticket.lease_epoch());
  }
  return serialized_ticket;
}

hyleon::dag::v1::ExchangeTicket MakeTicket(const std::string& exchange_id,
                                           const std::string& writer_task_id, uint32_t reader_index,
                                           uint64_t lease_epoch) {
  hyleon::dag::v1::ExchangeTicket ticket;
  ticket.set_exchange_id(exchange_id);
  ticket.set_writer_task_id(writer_task_id);
  ticket.set_reader_index(reader_index);
  ticket.set_lease_epoch(lease_epoch);
  return ticket;
}

std::string SerializeTicket(const hyleon::dag::v1::ExchangeTicket& ticket) {
  std::string output;
  if (!ticket.SerializeToString(&output)) {
    throw std::runtime_error("could not serialize exchange ticket");
  }
  return output;
}

struct StoredStream {
  std::vector<hyleon::dag::ArrowIpcBatch> batches;
  std::string schema;
  int64_t total_records = 0;
  int64_t total_bytes = 0;
  std::chrono::steady_clock::time_point expires_at;
};

class FlightServiceImpl final : public fl::FlightService::Service {
public:
  explicit FlightServiceImpl(std::string advertise_host)
      : advertise_host_(std::move(advertise_host)) {}

  void SetPort(uint32_t port) { port_ = port; }

  void Publish(const std::string& key, std::vector<hyleon::dag::ArrowIpcBatch> batches,
               uint32_t lease_seconds) {
    const std::lock_guard lock(mutex_);
    CleanupLocked();
    StoredStream stream;
    stream.expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(lease_seconds);
    if (!batches.empty()) {
      stream.schema = batches.front().schema;
      for (const auto& batch : batches) {
        stream.total_records += batch.num_rows;
        stream.total_bytes += batch.NumBytes();
      }
    }
    stream.batches = std::move(batches);
    streams_[key] = std::move(stream);
  }

  grpc::Status GetFlightInfo(grpc::ServerContext* context, const fl::FlightDescriptor* request,
                             fl::FlightInfo* response) override {
    (void)context;
    const std::string key = TicketKey(request->cmd());
    StoredStream stream;
    {
      const std::lock_guard lock(mutex_);
      CleanupLocked();
      auto iter = streams_.find(key);
      if (iter == streams_.end()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "exchange ticket not found or expired");
      }
      stream = iter->second;
    }
    response->set_ordered(true);
    response->set_schema(stream.schema);
    response->set_total_records(stream.total_records);
    response->set_total_bytes(stream.total_bytes);
    auto* endpoint = response->add_endpoint();
    endpoint->mutable_ticket()->set_ticket(request->cmd());
    auto* location = endpoint->add_location();
    location->set_uri("grpc://" + advertise_host_ + ":" + std::to_string(port_));
    return grpc::Status::OK;
  }

  grpc::Status DoGet(grpc::ServerContext* context, const fl::Ticket* request,
                     grpc::ServerWriter<fl::FlightData>* writer) override {
    (void)context;
    const std::string key = TicketKey(request->ticket());
    StoredStream stream;
    {
      const std::lock_guard lock(mutex_);
      CleanupLocked();
      auto iter = streams_.find(key);
      if (iter == streams_.end()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "exchange ticket not found or expired");
      }
      stream = iter->second;
    }
    for (const auto& batch : stream.batches) {
      fl::FlightData data;
      data.set_app_metadata("hyleon-dag-exchange-v1");
      data.set_data_header(batch.data_header);
      data.set_data_body(batch.data_body);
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
  uint32_t port_ = 0;
  std::mutex mutex_;
  std::map<std::string, StoredStream> streams_;
};

struct PullAttempt {
  bool ok = false;
  bool retryable = false;
  std::string error;
  std::vector<hyleon::dag::ArrowIpcBatch> batches;
};

PullAttempt PullOnce(const hyleon::dag::v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms) {
  PullAttempt result;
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

  grpc::ClientContext info_context;
  info_context.set_deadline(deadline);
  fl::FlightDescriptor descriptor;
  descriptor.set_type(fl::FlightDescriptor::CMD);
  descriptor.set_cmd(serialized);
  fl::FlightInfo info;
  const grpc::Status info_status = stub->GetFlightInfo(&info_context, descriptor, &info);
  if (!info_status.ok()) {
    result.retryable = info_status.error_code() == grpc::StatusCode::UNAVAILABLE ||
                       info_status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
                       info_status.error_code() == grpc::StatusCode::NOT_FOUND;
    result.error = "exchange GetFlightInfo failed for " + target + ": " +
                   info_status.error_message();
    return result;
  }
  const std::string schema = info.schema().empty() ? endpoint.arrow_schema_ipc() : info.schema();
  if (schema.empty()) {
    result.error = "exchange GetFlightInfo returned no Arrow schema";
    return result;
  }

  grpc::ClientContext get_context;
  get_context.set_deadline(deadline);
  fl::Ticket request;
  request.set_ticket(serialized);
  auto reader = stub->DoGet(&get_context, request);
  fl::FlightData data;
  while (reader->Read(&data)) {
    hyleon::dag::ArrowIpcBatch batch;
    batch.schema = schema;
    batch.data_header = data.data_header();
    batch.data_body = data.data_body();
    batch.num_rows = 0;
    result.batches.push_back(std::move(batch));
  }
  const grpc::Status status = reader->Finish();
  if (!status.ok()) {
    result.retryable = status.error_code() == grpc::StatusCode::UNAVAILABLE ||
                       status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
                       status.error_code() == grpc::StatusCode::NOT_FOUND;
    result.error = "exchange DoGet failed for " + target + ": " + status.error_message();
    return result;
  }
  if (result.batches.empty()) {
    result.error = "exchange " + endpoint.exchange_id() + " returned no Arrow IPC record batch";
    return result;
  }
  result.ok = true;
  return result;
}

}  // namespace

struct ExchangeServer::Impl {
  explicit Impl(std::string host) : advertise_host(std::move(host)) {}

  std::string advertise_host;
  std::unique_ptr<FlightServiceImpl> service;
  std::unique_ptr<grpc::Server> server;
  uint32_t port = 0;
};

ExchangeServer::ExchangeServer(std::string advertise_host)
    : impl_(std::make_unique<Impl>(std::move(advertise_host))) {}

ExchangeServer::~ExchangeServer() { Stop(); }

void ExchangeServer::Start() {
  if (impl_->server) return;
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
  impl_->service->SetPort(impl_->port);
}

void ExchangeServer::Stop() {
  if (impl_->server) {
    impl_->server->Shutdown();
    impl_->server.reset();
  }
  impl_->service.reset();
}

uint32_t ExchangeServer::Port() const { return impl_->port; }

const std::string& ExchangeServer::AdvertiseHost() const { return impl_->advertise_host; }

void ExchangeServer::PublishRaw(const std::string& ticket_key,
                                std::vector<hyleon::dag::ArrowIpcBatch> batches,
                                uint32_t lease_seconds) {
  if (!impl_->service) throw std::runtime_error("exchange server is not running");
  impl_->service->Publish(ticket_key, std::move(batches), lease_seconds);
}

bool ExchangeServer::Publish(const std::string& exchange_id, const std::string& writer_task_id,
                             uint32_t attempt, uint64_t lease_epoch,
                             const std::vector<hyleon::dag::ArrowIpcBatch>& batches,
                             uint32_t lease_seconds,
                             hyleon::dag::v1::ExchangeEndpoint& out_endpoint, std::string& error) {
  if (!impl_->service) {
    error = "exchange server is not running";
    return false;
  }
  if (batches.empty()) {
    error = "ExchangeWriter received no Arrow IPC record batches";
    return false;
  }
  for (const auto& batch : batches) {
    if (batch.schema.empty() || batch.data_header.empty()) {
      error = "ExchangeWriter received an incomplete Arrow IPC record batch";
      return false;
    }
    if (!batches.front().schema.empty() && batch.schema != batches.front().schema) {
      error = "ExchangeWriter received record batches with different Arrow schemas";
      return false;
    }
  }
  hyleon::dag::v1::ExchangeTicket ticket =
      MakeTicket(exchange_id, writer_task_id, 0, lease_epoch);
  const std::string serialized = SerializeTicket(ticket);
  impl_->service->Publish(TicketKey(serialized), batches, lease_seconds);
  out_endpoint.Clear();
  out_endpoint.set_exchange_id(exchange_id);
  out_endpoint.set_writer_task_id(writer_task_id);
  out_endpoint.set_host(impl_->advertise_host);
  out_endpoint.set_port(impl_->port);
  *out_endpoint.mutable_ticket() = ticket;
  out_endpoint.set_attempt(attempt);
  out_endpoint.set_lease_epoch(lease_epoch);
  out_endpoint.set_arrow_schema_ipc(batches.front().schema);
  return true;
}

bool ExchangeServer::Pull(const hyleon::dag::v1::ExchangeEndpoint& endpoint, uint32_t timeout_ms,
                          std::vector<hyleon::dag::ArrowIpcBatch>& out_batches,
                          std::string& error) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (true) {
    PullAttempt attempt = PullOnce(endpoint, timeout_ms);
    if (attempt.ok) {
      out_batches = std::move(attempt.batches);
      return true;
    }
    error = attempt.error;
    if (!attempt.retryable || std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace hyleon::server
