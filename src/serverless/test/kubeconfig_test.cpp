#include "hyleon/serverless/pod_client.hpp"
#include "hyleon/serverless/serverless_config.hpp"

#include <filesystem>
#include <fstream>
#include <string>

#include "catch.hpp"
using namespace ::hyleon::serverless;

namespace {

std::string WriteKubeconfig(const std::string& text) {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-kubeconfig-test";
  std::filesystem::create_directories(directory);
  const auto path = directory / "kubeconfig";
  std::ofstream file(path);
  file << text;
  return path.string();
}

}

TEST_CASE("Kubeconfig loads server, token, and certificate data", "[coordinator]") {
  ::hyleon::serverless::CoordinatorConfig config;
  config.kubeconfig = WriteKubeconfig(R"(
apiVersion: v1
kind: Config
clusters:
- cluster:
    certificate-authority-data: Y2E=
    server: https://127.0.0.1:6443
  name: test
users:
- name: test
  user:
    token: test-token
)");
  const ::hyleon::serverless::KubernetesAccess access =
      ::hyleon::serverless::LoadKubernetesAccess(config);
  REQUIRE((access.server == "https://127.0.0.1:6443"));
  REQUIRE((access.token == "test-token"));
  REQUIRE((access.ca_cert == "ca"));
  REQUIRE_FALSE(access.insecure_skip_tls_verify);
}

TEST_CASE("In-cluster access requires service account credentials", "[coordinator]") {
  ::hyleon::serverless::CoordinatorConfig config;
  config.kubeconfig.clear();
  REQUIRE_THROWS_AS(::hyleon::serverless::LoadKubernetesAccess(config),
                    ::hyleon::serverless::PodClientError);
}
