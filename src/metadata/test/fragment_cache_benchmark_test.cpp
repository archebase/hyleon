#include "metadata/metadata_store.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <ratio>
#include <string>
#include <system_error>
#include <utility>

#include "catch.hpp"
#include "hyleon/env.hpp"

namespace {

using hyleon::metadata::CatalogInfo;
using hyleon::metadata::CatalogOwnership;
using hyleon::metadata::CatalogStorage;
using hyleon::metadata::MetadataBackend;
using hyleon::metadata::MetadataConfig;
using hyleon::metadata::SchemaInfo;
using hyleon::metadata::TableInfo;
using hyleon::metadata::WriteResult;

constexpr int64_t kDefaultRecordCount = 100000;
constexpr int kRuns = 3;

struct RunTiming {
  double generate_ms = 0.0;
  double write_ms = 0.0;
  double read_ms = 0.0;
};

int64_t RecordCount() {
  const auto configured = hyleon::env::Read("HYLEON_FRAGMENT_BENCH_COUNT");
  if (!configured.has_value() || configured->empty()) {
    return kDefaultRecordCount;
  }
  try {
    const int64_t parsed = std::stoll(*configured);
    return parsed >= 0 ? parsed : kDefaultRecordCount;
  } catch (...) {
    return kDefaultRecordCount;
  }
}

std::string BuildFragmentsJson(int64_t count) {
  std::string json;
  json.reserve(static_cast<std::size_t>(count) * 64 + 2);
  json.push_back('[');
  for (int64_t index = 0; index < count; index++) {
    if (index > 0) {
      json.push_back(',');
    }
    json += "{\"fragment_id\":";
    json += std::to_string(index);
    json += ",\"num_rows\":";
    json += std::to_string(index % 1000);
    json += ",\"disk_bytes\":";
    json += std::to_string(1024 + index % 100000);
    json.push_back('}');
  }
  json.push_back(']');
  return json;
}

double MillisecondsSince(std::chrono::steady_clock::time_point started) {
  const auto elapsed = std::chrono::steady_clock::now() - started;
  return std::chrono::duration<double, std::milli>(elapsed).count();
}

double Minimum(const std::array<double, kRuns>& values) {
  return *std::min_element(values.begin(), values.end());
}

double Median(const std::array<double, kRuns>& values) {
  std::array<double, kRuns> sorted = values;
  std::sort(sorted.begin(), sorted.end());
  return sorted[kRuns / 2];
}

std::array<double, kRuns> Collect(const std::array<RunTiming, kRuns>& runs,
                                  double RunTiming::*member) {
  std::array<double, kRuns> values{};
  for (int index = 0; index < kRuns; index++) {
    values.at(index) = runs.at(index).*member;
  }
  return values;
}

struct ScratchDirectory {
  explicit ScratchDirectory(std::filesystem::path target) : directory(std::move(target)) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory, error);
    REQUIRE((!error));
  }

  ~ScratchDirectory() {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }

  ScratchDirectory(const ScratchDirectory&) = delete;
  ScratchDirectory& operator=(const ScratchDirectory&) = delete;
  ScratchDirectory(ScratchDirectory&&) = delete;
  ScratchDirectory& operator=(ScratchDirectory&&) = delete;

  std::filesystem::path directory;
};

}

TEST_CASE("fragment cache JSON round trip cost", "[fragment_cache_benchmark]") {
  const int64_t count = RecordCount();
  ScratchDirectory const scratch(std::filesystem::temp_directory_path() /
                                 "hyleon_fragment_cache_benchmark_test");
  const auto backend = hyleon::env::Read("HYLEON_FRAGMENT_BENCH_BACKEND").value_or("duckdb");
  MetadataConfig config;
  std::string backend_name = "duckdb";
  if (backend == "postgres") {
    const auto dsn = hyleon::env::Read("HYLEON_METADATA_TEST_DSN");
    REQUIRE((dsn.has_value() && !dsn.value_or("").empty()));
    config.backend = MetadataBackend::Postgres;
    config.dsn = dsn.value_or("");
    backend_name = "postgres";
  } else {
    REQUIRE((backend == "duckdb"));
    config.backend = MetadataBackend::Duckdb;
    config.path = (scratch.directory / "metadata.duckdb").string();
  }
  auto store = hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();

  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  CatalogInfo catalog;
  REQUIRE((store->CreateCatalog("benchmark_" + suffix, (scratch.directory / "lake").string(),
                                CatalogStorage::Local, CatalogOwnership::Managed, "",
                                catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store->CreateSchema(catalog.id, "main", "main", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store->CreateTable(schema.id, "events", "main/events.lance", "s1", table) ==
           WriteResult::Changed));

  std::array<RunTiming, kRuns> runs{};
  std::size_t json_bytes = 0;
  for (int index = 0; index < kRuns; index++) {
    auto started = std::chrono::steady_clock::now();
    std::string const json = BuildFragmentsJson(count);
    runs.at(index).generate_ms = MillisecondsSince(started);
    json_bytes = json.size();

    const int64_t version = index + 1;
    const int64_t expected = index;
    started = std::chrono::steady_clock::now();
    const WriteResult written =
        store->UpdateTableCatalogFragments(table.id, json, version, expected);
    runs.at(index).write_ms = MillisecondsSince(started);
    REQUIRE((written == WriteResult::Changed));

    TableInfo read;
    started = std::chrono::steady_clock::now();
    const bool found = store->GetTableById(table.id, read);
    runs.at(index).read_ms = MillisecondsSince(started);
    REQUIRE(found);
    REQUIRE((read.fragments_version == version));
    REQUIRE((read.catalog_fragments_json == json));
  }

  const auto generate = Collect(runs, &RunTiming::generate_ms);
  const auto write = Collect(runs, &RunTiming::write_ms);
  const auto read = Collect(runs, &RunTiming::read_ms);
  std::cout << "[fragment-cache-benchmark]" << " backend=" << backend_name << " records=" << count
            << " json_bytes=" << json_bytes << " generate_ms_median=" << Median(generate)
            << " generate_ms_min=" << Minimum(generate) << " write_ms_median=" << Median(write)
            << " write_ms_min=" << Minimum(write) << " read_ms_median=" << Median(read)
            << " read_ms_min=" << Minimum(read) << '\n';

  store.reset();
  std::error_code error;
  std::filesystem::remove_all(scratch.directory, error);
}
