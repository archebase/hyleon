#include "algorithm_mock_server.hpp"

#include "hyleon/testing/http_mock_server.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
namespace duckdb::hyleon::functions::algorithm {}
using namespace duckdb::hyleon::functions::algorithm;
using namespace ::hyleon::testing;

namespace hyleon::testing {
namespace {

std::string Reply(int status, const std::string& body) {
  const auto* const reason = status == 200 ? "OK" : "Mock Status";
  return "HTTP/1.1 " + std::to_string(status) + " " + reason +
         "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
         "\r\nConnection: close\r\n\r\n" + body;
}

}

MockAlgorithmGateway::~MockAlgorithmGateway() {
  Stop();
}

void MockAlgorithmGateway::Start(int status, std::string body, int64_t delay_ms) {
  Start([status, body = std::move(body)](
            const std::string&, const std::string&) { return MockGatewayAnswer{status, body}; },
        delay_ms);
}

void MockAlgorithmGateway::Start(MockGatewayHandler handler, int64_t delay_ms) {
  if (Started()) {
    throw std::runtime_error("MockAlgorithmGateway::Start called on a started server");
  }
  handler_ = std::move(handler);
  delay_ms_ = delay_ms;
  StartListening();
}

void MockAlgorithmGateway::Serve(int fd) {
  const auto request = ReadRequest(fd);
  if (!request) {
    return;
  }
  RecordRequest(*request);
  MockGatewayAnswer answer{500, "no handler installed"};
  if (handler_ != nullptr) {
    try {
      answer = handler_(request->path, request->body);
    } catch (const std::exception& error) {
      answer = MockGatewayAnswer{500, std::string("mock handler failed: ") + error.what()};
    }
  }
  if (delay_ms_ > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
  }
  WriteResponse(fd, Reply(answer.first, answer.second));
}

std::vector<std::string> MockAlgorithmGateway::Paths() const {
  std::vector<std::string> paths;
  for (const auto& request : Records()) {
    paths.push_back(request.path);
  }
  return paths;
}

std::vector<std::string> MockAlgorithmGateway::Bodies() const {
  std::vector<std::string> bodies;
  for (const auto& request : Records()) {
    bodies.push_back(request.body);
  }
  return bodies;
}

}
