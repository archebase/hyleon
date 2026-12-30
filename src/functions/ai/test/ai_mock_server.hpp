#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "hyleon/testing/http_mock_server.hpp"
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
using namespace ::hyleon::testing;

namespace hyleon::testing {

class MockAiServer : public HttpMockServer {
public:
  MockAiServer() = default;
  ~MockAiServer() override;

  MockAiServer(const MockAiServer&) = delete;
  MockAiServer& operator=(const MockAiServer&) = delete;
  MockAiServer(MockAiServer&&) = delete;
  MockAiServer& operator=(MockAiServer&&) = delete;

  void Start();

  std::vector<std::string> Requests(const std::string& fragment) const;

  std::vector<std::string> Paths() const;

  int64_t RequestCount(const std::string& fragment) const;

  int64_t MaxConcurrentRequests() const;

private:
  void Serve(int fd) override;
  bool ServeOne(int fd);
  void HandleConnection(int fd) override;
  void EnterRequest();
  void LeaveRequest();
  static void DelayResponse(const std::string& body);
  int FlakyStatus(const std::string& body);

  int64_t in_flight_ = 0;
  int64_t max_in_flight_ = 0;
  std::unordered_map<std::string, int64_t> flaky_attempts_;
};

}
