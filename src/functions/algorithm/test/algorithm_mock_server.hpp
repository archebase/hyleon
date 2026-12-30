#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "hyleon/testing/http_mock_server.hpp"
namespace duckdb::hyleon::functions::algorithm {}
using namespace duckdb::hyleon::functions::algorithm;
using namespace ::hyleon::testing;

namespace hyleon::testing {

using MockGatewayAnswer = std::pair<int, std::string>;
using MockGatewayHandler =
    std::function<MockGatewayAnswer(const std::string& path, const std::string& body)>;

class MockAlgorithmGateway : public HttpMockServer {
public:
  MockAlgorithmGateway() = default;
  ~MockAlgorithmGateway() override;

  MockAlgorithmGateway(const MockAlgorithmGateway&) = delete;
  MockAlgorithmGateway& operator=(const MockAlgorithmGateway&) = delete;
  MockAlgorithmGateway(MockAlgorithmGateway&&) = delete;
  MockAlgorithmGateway& operator=(MockAlgorithmGateway&&) = delete;

  void Start(int status, std::string body, int64_t delay_ms = 0);
  void Start(MockGatewayHandler handler, int64_t delay_ms = 0);

  std::vector<std::string> Paths() const;
  std::vector<std::string> Bodies() const;

private:
  void Serve(int fd) override;

  MockGatewayHandler handler_;
  int64_t delay_ms_ = 0;
};

}
