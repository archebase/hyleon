#include "hyleon/storage/sql/lance_metadata_store.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/extension/session_option.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <chrono>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

using namespace hyleon::storage;
using namespace ::duckdb;
using namespace hyleon::extension;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::storage {

namespace {

constexpr const char* kHyleonMetadataStoreKey = "hyleon.metadata_store.v1";

[[noreturn]] void ThrowUnknownMetadataBackend(const string& value) {
  throw InvalidInputException(
      "Unknown metadata backend '%s': expected %s", value,
      ::hyleon::metadata::AcceptableNames(::hyleon::metadata::MetadataBackend::Duckdb));
}

::hyleon::metadata::MetadataBackend ResolveMetadataBackend(const string& value) {
  const auto parsed = ::hyleon::metadata::ParseMetadataBackend(value);
  if (!parsed) {
    ThrowUnknownMetadataBackend(value);
  }
  return *parsed;
}

class MetadataStoreEntry final : public ObjectCacheEntry {
public:
  MetadataStoreEntry() = default;
  ~MetadataStoreEntry() override = default;
  MetadataStoreEntry(const MetadataStoreEntry&) = delete;
  MetadataStoreEntry& operator=(const MetadataStoreEntry&) = delete;
  MetadataStoreEntry(MetadataStoreEntry&&) = delete;
  MetadataStoreEntry& operator=(MetadataStoreEntry&&) = delete;

  static string ObjectType() {
    return "hyleon_metadata_store";
  }
  string GetObjectType() override {
    return ObjectType();
  }
  [[nodiscard]] optional_idx GetEstimatedCacheMemory() const override {
    return optional_idx{};
  }

  std::mutex lock;
  std::unique_ptr<::hyleon::metadata::MetadataStore> store;
  std::optional<::hyleon::metadata::MetadataConfig> config;
};

constexpr const char* kRoleMetadataSessionKey = "hyleon_role_metadata_session.v1";

struct RoleMetadataSessionState final : public ClientContextState {
  std::unique_ptr<::hyleon::metadata::MetadataStore> store;
  std::vector<RoleMetadataCommitAction> commit_actions;

  RoleMetadataSessionState() = default;
  ~RoleMetadataSessionState() override {
    RollbackQuietly();
  }
  RoleMetadataSessionState(const RoleMetadataSessionState&) = delete;
  RoleMetadataSessionState& operator=(const RoleMetadataSessionState&) = delete;
  RoleMetadataSessionState(RoleMetadataSessionState&&) = delete;
  RoleMetadataSessionState& operator=(RoleMetadataSessionState&&) = delete;

  void TransactionCommit([[maybe_unused]] MetaTransaction& transaction,
                         ClientContext& context) override {
    if (!store && commit_actions.empty()) {
      return;
    }
    auto active_store = std::move(store);
    auto actions = std::move(commit_actions);
    if (active_store) {
      active_store->CommitSessionTransaction();
    }
    if (!actions.empty()) {
      context.transaction.BeginTransaction();
      try {
        for (auto& action : actions) {
          action(context);
        }
        context.transaction.Commit();
      } catch (...) {
        if (context.transaction.HasActiveTransaction()) {
          try {
            context.transaction.Rollback(nullptr);
          } catch (...) {
            (void)0;
          }
        }
        throw;
      }
    }
  }

  void TransactionRollback([[maybe_unused]] MetaTransaction& transaction,
                           [[maybe_unused]] ClientContext& context) override {
    RollbackQuietly();
  }

  void TransactionRollback([[maybe_unused]] MetaTransaction& transaction,
                           [[maybe_unused]] ClientContext& context,
                           [[maybe_unused]] optional_ptr<ErrorData> error) override {
    RollbackQuietly();
  }

  void RollbackQuietly() {
    auto active_store = std::move(store);
    commit_actions.clear();
    if (!active_store) {
      return;
    }
    try {
      active_store->RollbackSessionTransaction();
    } catch (...) {
      (void)0;
    }
  }
};

bool SameMetadataConfig(const ::hyleon::metadata::MetadataConfig& left,
                        const ::hyleon::metadata::MetadataConfig& right) {
  return left.backend == right.backend && left.path == right.path && left.dsn == right.dsn &&
         left.pool_size == right.pool_size;
}

void RefuseMetadataSettingChange(ClientContext& context, std::string_view name,
                                 const string& value) {
  auto entry =
      ObjectCache::GetObjectCache(context).Get<MetadataStoreEntry>(kHyleonMetadataStoreKey);
  if (!entry) {
    return;
  }
  const std::optional<::hyleon::metadata::MetadataConfig> opened = entry->config;
  if (!opened) {
    return;
  }
  auto candidate = *opened;
  if (name == kHyleonMetadataOptionPath) {
    candidate.path = value;
  } else if (name == kHyleonMetadataOptionDsn) {
    candidate.dsn = value;
  } else {
    candidate.backend = ResolveMetadataBackend(value);
  }
  if (SameMetadataConfig(*opened, candidate)) {
    return;
  }
  throw InvalidInputException(
      "The metadata store is process wide and is already open with another backend, path, dsn or "
      "pool size; "
      "%s cannot be changed after it has been opened",
      string(name));
}

void SetMetadataBackend(ClientContext& context, [[maybe_unused]] SetScope scope, Value& parameter) {
  RefuseMetadataSettingChange(context, kHyleonMetadataOptionBackend, parameter.ToString());
}

void SetMetadataPath(ClientContext& context, [[maybe_unused]] SetScope scope, Value& parameter) {
  RefuseMetadataSettingChange(context, kHyleonMetadataOptionPath, parameter.ToString());
}

void SetMetadataDsn(ClientContext& context, [[maybe_unused]] SetScope scope, Value& parameter) {
  RefuseMetadataSettingChange(context, kHyleonMetadataOptionDsn, parameter.ToString());
}

bool TryReadMetadataConfig(ClientContext& context, ::hyleon::metadata::MetadataConfig& config) {
  const auto backend = hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                                         kHyleonMetadataOptionBackend);
  config.path = hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                                  kHyleonMetadataOptionPath);
  config.dsn = hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                                 kHyleonMetadataOptionDsn);
  if (config.path.empty() && config.dsn.empty()) {
    return false;
  }
  config.backend = ResolveMetadataBackend(backend);
  if (config.backend == ::hyleon::metadata::MetadataBackend::Postgres && config.dsn.empty()) {
    throw InvalidInputException("The postgres metadata backend needs hyleon_metadata_dsn");
  }
  config.pool_size = hyleon::extension::ReadOptionInteger(context, HYLEON_METADATA_OPTIONS(),
                                                          kHyleonMetadataOptionPoolSize);
  if (config.pool_size < 1 || config.pool_size > 255) {
    throw InvalidInputException("hyleon_metadata_pool_size must be between 1 and 255");
  }
  return true;
}

int64_t ParseSnapshotTime(const string& input) {
  string text = input;
  ::hyleon::common::TrimSpaceInPlace(text);
  if (text.empty()) {
    throw InvalidInputException("hyleon_snapshot_time cannot be empty");
  }
  if (!text.empty() && (text.back() == 'Z' || text.back() == 'z')) {
    text.pop_back();
  }
  for (char& c : text) {
    if (c == 'T' || c == 't') {
      c = ' ';
    }
  }
  std::tm tm{};
  std::istringstream stream(text);
  stream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
  if (stream.fail()) {
    throw InvalidInputException(
        "hyleon_snapshot_time must be a UTC timestamp like YYYY-MM-DD HH:MM:SS");
  }
  string extra;
  if (stream >> extra) {
    throw InvalidInputException(
        "hyleon_snapshot_time must be a UTC timestamp like YYYY-MM-DD HH:MM:SS");
  }
  const std::chrono::year_month_day date{std::chrono::year{tm.tm_year + 1900},
                                         std::chrono::month{static_cast<unsigned>(tm.tm_mon + 1)},
                                         std::chrono::day{static_cast<unsigned>(tm.tm_mday)}};
  const std::chrono::sys_days utc_day{date};
  const auto utc_point = utc_day.time_since_epoch() + std::chrono::hours{tm.tm_hour} +
                         std::chrono::minutes{tm.tm_min} + std::chrono::seconds{tm.tm_sec};
  const std::time_t value =
      static_cast<std::time_t>(std::chrono::duration_cast<std::chrono::seconds>(utc_point).count());
  if (value < 0) {
    throw InvalidInputException("hyleon_snapshot_time is before the Unix epoch");
  }
  return static_cast<int64_t>(value);
}

}

void RegisterMetadataOptions(DBConfig& config) {
  const auto& spec = HYLEON_METADATA_OPTIONS();
  for (const auto& option : spec) {
    set_option_callback_t setter = nullptr;
    if (option.name == kHyleonMetadataOptionBackend) {
      setter = SetMetadataBackend;
    } else if (option.name == kHyleonMetadataOptionPath) {
      setter = SetMetadataPath;
    } else if (option.name == kHyleonMetadataOptionDsn) {
      setter = SetMetadataDsn;
    }
    config.AddExtensionOption(Identifier(string(option.name)), string(option.description),
                              LogicalType(option.type), option.default_value, setter);
  }
}

void UnregisterTable(ClientContext& context, const RegistrationPath& path) {
  ::hyleon::metadata::MetadataConfig config;
  if (!TryReadMetadataConfig(context, config)) {
    return;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(path.catalog, catalog)) {
    return;
  }
  ::hyleon::metadata::SchemaInfo schema;
  if (!store.GetSchema(catalog.id, path.schema, schema)) {
    return;
  }
  ::hyleon::metadata::RequireChanged(
      store.DropTable(schema.id, path.table),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Drop, "table", path.table});
}

void UnregisterSchema(ClientContext& context, const RegistrationPath& path) {
  ::hyleon::metadata::MetadataConfig config;
  if (!TryReadMetadataConfig(context, config)) {
    return;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(path.catalog, catalog)) {
    return;
  }
  ::hyleon::metadata::RequireChanged(
      store.DropSchema(catalog.id, path.schema),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Drop, "schema", path.schema,
                                           true});
}

bool MetadataStoreConfigured(ClientContext& context) {
  ::hyleon::metadata::MetadataConfig config;
  return TryReadMetadataConfig(context, config);
}

string GetDefaultStorageLocation(ClientContext& context) {
  return hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                           kHyleonDefaultStorageLocation);
}

bool SnapshotOverrideConfigured(ClientContext& context) {
  const auto tsn = hyleon::extension::ReadOptionInteger(context, HYLEON_METADATA_OPTIONS(),
                                                        kHyleonSnapshotOptionTsn);
  const auto time = hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                                      kHyleonSnapshotOptionTime);
  return tsn >= 0 || !time.empty();
}

std::optional<int64_t> ResolveSnapshotOverride(ClientContext& context,
                                               ::hyleon::metadata::MetadataStore& store) {
  const auto tsn = hyleon::extension::ReadOptionInteger(context, HYLEON_METADATA_OPTIONS(),
                                                        kHyleonSnapshotOptionTsn);
  const auto time = hyleon::extension::ReadOptionText(context, HYLEON_METADATA_OPTIONS(),
                                                      kHyleonSnapshotOptionTime);
  const int selected = (tsn >= 0 ? 1 : 0) + (!time.empty() ? 1 : 0);
  if (selected == 0) {
    return std::nullopt;
  }
  if (selected > 1) {
    throw InvalidInputException("set only one of hyleon_snapshot_tsn, hyleon_snapshot_time");
  }
  int64_t snapshot_tsn = tsn;
  if (!time.empty()) {
    const auto unix_seconds = ParseSnapshotTime(time);
    (void)store.SnapshotAtTime(unix_seconds, snapshot_tsn);
  }
  const auto current = store.CurrentCommitTsn();
  if (snapshot_tsn < 0 || snapshot_tsn > current) {
    throw InvalidInputException("time travel snapshot %lld is not available at current commit %lld",
                                snapshot_tsn, current);
  }
  const auto retention_seconds = hyleon::extension::ReadOptionInteger(
      context, HYLEON_METADATA_OPTIONS(), kHyleonTransactionOptionSnapshotRetentionSeconds);
  if (retention_seconds > 0) {
    const auto watermark = store.GcWatermark(retention_seconds);
    if (snapshot_tsn < watermark) {
      throw InvalidInputException("time travel snapshot %lld is older than the GC watermark %lld",
                                  snapshot_tsn, watermark);
    }
  }
  return snapshot_tsn;
}

void RequireWritableSnapshot(ClientContext& context) {
  if (SnapshotOverrideConfigured(context)) {
    throw InvalidInputException("time travel snapshots are read-only");
  }
}

::hyleon::metadata::MetadataStore& GetMetadataStore(ClientContext& context) {
  auto& cache = ObjectCache::GetObjectCache(context);
  auto entry = cache.GetOrCreate<MetadataStoreEntry>(kHyleonMetadataStoreKey);
  if (!entry) {
    throw IOException("Cannot cache the metadata store");
  }
  const std::lock_guard<std::mutex> guard(entry->lock);
  ::hyleon::metadata::MetadataConfig config;
  if (!TryReadMetadataConfig(context, config)) {
    throw InvalidInputException(
        "The metadata store is not configured: set hyleon_metadata_path or hyleon_metadata_dsn");
  }
  const std::optional<::hyleon::metadata::MetadataConfig> opened = entry->config;
  if (opened) {
    if (!SameMetadataConfig(*opened, config)) {
      throw InvalidInputException(
          "The metadata store is process wide and is already open with another backend, path, dsn "
          "or pool size; hyleon_metadata_backend, hyleon_metadata_path, hyleon_metadata_dsn and "
          "hyleon_metadata_pool_size cannot be changed after it has been opened");
    }
    return *entry->store;
  }
  try {
    entry->store = ::hyleon::metadata::CreateMetadataStore(config);
    entry->store->Initialize();
  } catch (const ::hyleon::metadata::MetadataError& error) {
    throw IOException("Cannot open the metadata store (%s): %s",
                      std::string(::hyleon::metadata::NameOf(config.backend)), error.what());
  }
  entry->config = config;
  return *entry->store;
}

::hyleon::metadata::MetadataStore& GetAuthMetadataStore(ClientContext& context) {
  auto state = context.registered_state->Get<RoleMetadataSessionState>(kRoleMetadataSessionKey);
  if (state && state->store) {
    return *state->store;
  }
  return GetMetadataStore(context);
}

void BeginRoleMetadataSession(ClientContext& context) {
  if (context.transaction.IsAutoCommit()) {
    return;
  }
  auto& state =
      *context.registered_state->GetOrCreate<RoleMetadataSessionState>(kRoleMetadataSessionKey);
  if (state.store) {
    return;
  }
  auto& cache = ObjectCache::GetObjectCache(context);
  auto entry = cache.Get<MetadataStoreEntry>(kHyleonMetadataStoreKey);
  if (!entry) {
    (void)GetMetadataStore(context);
    entry = cache.Get<MetadataStoreEntry>(kHyleonMetadataStoreKey);
  }
  if (!entry || !entry->config) {
    throw IOException("Cannot cache the metadata session store");
  }
  std::optional<::hyleon::metadata::MetadataConfig> snapshot;
  {
    const std::lock_guard<std::mutex> guard(entry->lock);
    if (!entry->config) {
      throw IOException("The metadata store session is not initialized");
    }
    snapshot = entry->config;
  }
  if (!snapshot) {
    throw IOException("The metadata store session is not initialized");
  }
  ::hyleon::metadata::MetadataConfig config = *snapshot;
  config.pool_size = 1;
  std::unique_ptr<::hyleon::metadata::MetadataStore> session;
  try {
    session = ::hyleon::metadata::CreateMetadataStore(config);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    throw IOException("Cannot open the metadata session store: %s", error.what());
  }
  session->BeginSessionTransaction();
  state.store = std::move(session);
}

void AddRoleMetadataCommitAction(ClientContext& context, RoleMetadataCommitAction action) {
  auto state = context.registered_state->Get<RoleMetadataSessionState>(kRoleMetadataSessionKey);
  if (state && state->store) {
    state->commit_actions.push_back(std::move(action));
    return;
  }
  action(context);
}

}
