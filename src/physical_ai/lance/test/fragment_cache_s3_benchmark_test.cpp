#include <ratio>
#include <span>
#include "lance_common.hpp"
#include "lance_ffi.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

#include "catch.hpp"
#include "duckdb/common/file_system.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double ElapsedMs(Clock::time_point started) {
  return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
}

}

TEST_CASE("S3 manifest version lookup and open cost", "[fragment_cache_s3_benchmark]") {
  const std::string uri = duckdb::FileSystem::GetEnvVariable("HYLEON_S3_BENCH_URI");
  const std::string access_key = duckdb::FileSystem::GetEnvVariable("AWS_ACCESS_KEY_ID");
  const std::string secret_key = duckdb::FileSystem::GetEnvVariable("AWS_SECRET_ACCESS_KEY");
  if (uri.empty() || access_key.empty() || secret_key.empty()) {
    WARN(
        "set HYLEON_S3_BENCH_URI, AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY to run the S3 "
        "benchmark");
    return;
  }
  const std::string region = duckdb::FileSystem::GetEnvVariable("AWS_REGION");
  const std::string endpoint = duckdb::FileSystem::GetEnvVariable("AWS_ENDPOINT_URL");
  const std::string open_uri = uri;
  const std::string region_value = region.empty() ? "us-east-1" : region;
  std::string endpoint_value = endpoint.empty() ? "https://s3.example.com" : endpoint;
  const std::string vhost_env = duckdb::FileSystem::GetEnvVariable("HYLEON_S3_BENCH_VHOST");
  const std::string vhost_value = vhost_env.empty() ? "true" : vhost_env;
  if (vhost_value == "true") {
    const auto bucket_start = open_uri.find("://");
    const auto bucket_end = open_uri.find('/', bucket_start + 3);
    const auto bucket = open_uri.substr(bucket_start + 3, bucket_end - bucket_start - 3);
    endpoint_value = duckdb::LanceEndpointWithBucket(endpoint_value, bucket);
  }
  std::array<const char*, 5> keys = {"aws_access_key_id", "aws_secret_access_key", "aws_region",
                                     "aws_endpoint", "aws_virtual_hosted_style_request"};
  std::array<const char*, 5> values = {access_key.c_str(), secret_key.c_str(), region_value.c_str(),
                                       endpoint_value.c_str(), vhost_value.c_str()};
  constexpr size_t kOptionCount = std::size(keys);
  constexpr int kVersionRuns = 5;
  constexpr int kOpenRuns = 3;

  std::array<double, kVersionRuns> version_ms{};
  bool version_lookup_ok = true;
  for (int index = 0; index < kVersionRuns; index++) {
    const auto started = Clock::now();
    const int64_t version = lance_dataset_latest_version_with_storage_options(
        open_uri.c_str(), keys.data(), values.data(), kOptionCount);
    version_ms.at(index) = ElapsedMs(started);
    if (version < 0) {
      std::cerr << "S3 version lookup error: " << lance_last_error_message()
                << " | raw: " << lance_last_error_raw() << "\n";
      version_lookup_ok = false;
      break;
    }
  }
  if (version_lookup_ok) {
    std::sort(version_ms.begin(), version_ms.end());
  }

  std::array<double, kOpenRuns> open_ms{};
  int64_t dataset_version = -1;
  size_t fragment_count = 0;
  uint64_t disk_bytes = 0;
  for (int index = 0; index < kOpenRuns; index++) {
    const auto started = Clock::now();
    void* const dataset = lance_open_dataset_with_storage_options(open_uri.c_str(), keys.data(),
                                                                  values.data(), kOptionCount);
    open_ms.at(index) = ElapsedMs(started);
    if (dataset == nullptr) {
      std::cerr << "S3 dataset open error: " << lance_last_error_message()
                << " | raw: " << lance_last_error_raw() << "\n";
      REQUIRE((false));
    }
    dataset_version = lance_dataset_version(dataset);
    size_t count = 0;
    auto* fragments = lance_dataset_list_fragment_stats(dataset, &count);
    REQUIRE((fragments != nullptr));
    fragment_count = count;
    disk_bytes = 0;
    const std::span<const LanceFragmentStats> fragment_stats(fragments, count);
    for (const auto& fragment : fragment_stats) {
      if (fragment.disk_bytes_complete != 0) {
        disk_bytes += fragment.disk_bytes;
      }
    }
    lance_free_fragment_stats_list(fragments, count);
    lance_close_dataset(dataset);
  }
  std::sort(open_ms.begin(), open_ms.end());
  REQUIRE(version_lookup_ok);

  std::cout << "[fragment-cache-s3-benchmark]" << " uri=" << uri << " versions=" << dataset_version
            << " fragments=" << fragment_count << " disk_bytes=" << disk_bytes
            << " version_lookup_ms_median=" << version_ms[kVersionRuns / 2]
            << " version_lookup_ms_min=" << version_ms.front()
            << " open_manifest_ms_median=" << open_ms[kOpenRuns / 2]
            << " open_manifest_ms_min=" << open_ms.front() << '\n';
}
