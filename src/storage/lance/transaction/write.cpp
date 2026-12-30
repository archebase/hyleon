#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include "duckdb/hyleon/auth/access_control.hpp"

#include "duckdb/hyleon/extension/copy_options.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/transaction/write.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <utility>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;
namespace hyleon::testing {
void LanceWriteWarnReplacedVersionsLeft(::duckdb::ClientContext& context,
                                        const std::string& dataset_path,
                                        const std::exception& error);
}

namespace duckdb::hyleon::storage::lance::transaction {

struct LanceWriteBindData : public FunctionData {
  string mode = "create";
  string data_storage_version;
  uint64_t max_rows_per_file = kLanceDefaultMaxRowsPerFile;
  uint64_t max_rows_per_group = kLanceDefaultMaxRowsPerGroup;
  uint64_t max_bytes_per_file = kLanceDefaultMaxBytesPerFile;
  bool normalize_vectors = true;
  bool prune_previous_versions = false;
  std::optional<RegistrationPath> replaced_table;
  std::optional<RegistrationPath> created_table;
  string created_table_location;
  bool created_table_replaces_row = false;

  vector<string> names;
  vector<LogicalType> types;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    auto result = make_uniq<LanceWriteBindData>();
    result->mode = mode;
    result->data_storage_version = data_storage_version;
    result->max_rows_per_file = max_rows_per_file;
    result->max_rows_per_group = max_rows_per_group;
    result->max_bytes_per_file = max_bytes_per_file;
    result->normalize_vectors = normalize_vectors;
    result->prune_previous_versions = prune_previous_versions;
    result->replaced_table = replaced_table;
    result->created_table = created_table;
    result->created_table_location = created_table_location;
    result->created_table_replaces_row = created_table_replaces_row;
    result->names = names;
    result->types = types;
    return result;
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceWriteBindData>();
    const bool same_replaced_table =
        replaced_table.has_value() == other.replaced_table.has_value() &&
        (!replaced_table || (replaced_table->catalog == other.replaced_table->catalog &&
                             replaced_table->schema == other.replaced_table->schema &&
                             replaced_table->table == other.replaced_table->table));
    return mode == other.mode && data_storage_version == other.data_storage_version &&
           max_rows_per_file == other.max_rows_per_file &&
           max_rows_per_group == other.max_rows_per_group &&
           max_bytes_per_file == other.max_bytes_per_file &&
           normalize_vectors == other.normalize_vectors &&
           prune_previous_versions == other.prune_previous_versions && same_replaced_table &&
           names == other.names && types == other.types;
  }
};

struct LanceWriteGlobalState : public GlobalFunctionData {
  LanceWriteGlobalState(vector<string> column_names_p, vector<LogicalType> column_types_p)
      : sink(std::move(column_names_p), std::move(column_types_p)) {}

  string cache_key;
  string open_path;
  vector<string> option_keys;
  vector<string> option_values;
  LanceWriterSink sink;
  bool dataset_existed = false;
  bool finished = false;

  ~LanceWriteGlobalState() override {
    HyleonRunIgnoringExceptions([&] {
      HyleonRunAndRethrowFatalAsFatal([&] {
        sink.Close();
        if (finished || dataset_existed || open_path.empty()) {
          return;
        }
        HyleonRunIgnoringExceptions(
            [&] { RemoveLanceDatasetWithOptions(open_path, option_keys, option_values); });
      });
    });
  }
  LanceWriteGlobalState(const LanceWriteGlobalState&) = delete;
  LanceWriteGlobalState& operator=(const LanceWriteGlobalState&) = delete;
  LanceWriteGlobalState(LanceWriteGlobalState&&) = delete;
  LanceWriteGlobalState& operator=(LanceWriteGlobalState&&) = delete;
};

struct LanceWriteLocalState : public LocalFunctionData {};

namespace {

using duckdb::hyleon::extension::CopyOptionTable;

const CopyOptionTable& kLanceWriteCopyOptions() {
  static const CopyOptionTable table = {
      {"mode", LogicalType::VARCHAR},
      {"data_storage_version", LogicalType::VARCHAR},
      {"max_rows_per_file", LogicalType::UBIGINT},
      {"max_rows_per_group", LogicalType::UBIGINT},
      {"max_bytes_per_file", LogicalType::UBIGINT},
      {"normalize_vectors", LogicalType::BOOLEAN},
  };
  return table;
}

void LanceWriteCopyOptions([[maybe_unused]] ClientContext& context, CopyOptionsInput& input) {
  kLanceWriteCopyOptions().Register(input);
}

void ApplyFragmentSizeSetting(ClientContext& context, LanceWriteBindData& bind_data) {
  const auto default_rows = kLanceDefaultMaxRowsPerFile;
  const auto rows = duckdb::hyleon::extension::ReadSessionOptionValue(context, LANCE_OPTIONS(),
                                                                      kLanceOptionMaxRowsPerFile)
                        .GetValue<uint64_t>();
  if (rows != 0 && bind_data.max_rows_per_file == default_rows) {
    bind_data.max_rows_per_file = rows;
  }
  const auto default_bytes = kLanceDefaultMaxBytesPerFile;
  const auto bytes = duckdb::hyleon::extension::ReadSessionOptionValue(context, LANCE_OPTIONS(),
                                                                       kLanceOptionMaxBytesPerFile)
                         .GetValue<uint64_t>();
  if (bytes != 0 && bind_data.max_bytes_per_file == default_bytes) {
    bind_data.max_bytes_per_file = bytes;
  }
}

unique_ptr<FunctionData> LanceWriteBind(ClientContext& context, CopyFunctionBindInput& input,
                                        const vector<Identifier>& names,
                                        const vector<LogicalType>& sql_types) {
  auto bind_data = make_uniq<LanceWriteBindData>();
  bind_data->names.reserve(names.size());
  for (const auto& name : names) {
    bind_data->names.push_back(name.GetIdentifierName());
  }
  bind_data->types = sql_types;

  const auto& info = input.info;
  const auto mode = ::hyleon::common::text::FoldAscii(
      kLanceWriteCopyOptions().Read(info, "mode", bind_data->mode));
  if (mode != "create" && mode != "append" && mode != "overwrite") {
    throw BinderException("mode must be one of [create, append, overwrite]");
  }
  bind_data->mode = mode;
  bind_data->data_storage_version = kLanceWriteCopyOptions().Read(info, "data_storage_version", "");
  if (bind_data->data_storage_version.empty() &&
      info.options.find(Identifier("data_storage_version")) != info.options.end()) {
    throw BinderException("data_storage_version cannot be empty");
  }
  bind_data->max_rows_per_file = static_cast<uint64_t>(
      kLanceWriteCopyOptions().Read(info, "max_rows_per_file", kLanceDefaultMaxRowsPerFile));
  bind_data->max_rows_per_group = static_cast<uint64_t>(
      kLanceWriteCopyOptions().Read(info, "max_rows_per_group", kLanceDefaultMaxRowsPerGroup));
  bind_data->max_bytes_per_file = static_cast<uint64_t>(
      kLanceWriteCopyOptions().Read(info, "max_bytes_per_file", kLanceDefaultMaxBytesPerFile));
  if (info.options.find(Identifier("normalize_vectors")) != info.options.end()) {
    bind_data->normalize_vectors = kLanceWriteCopyOptions().Read(info, "normalize_vectors");
  }
  ApplyFragmentSizeSetting(context, *bind_data);

  return bind_data;
}

}

void LanceWritePruneReplacedVersions(FunctionData& bind_data) {
  bind_data.Cast<LanceWriteBindData>().prune_previous_versions = true;
}

void LanceWriteUnregisterReplacedTable(FunctionData& bind_data, RegistrationPath path) {
  bind_data.Cast<LanceWriteBindData>().replaced_table = std::move(path);
}

void LanceWriteCreatedTable(FunctionData& bind_data, RegistrationPath path,
                            string registry_location, bool replaces_row) {
  auto& cast = bind_data.Cast<LanceWriteBindData>();
  cast.created_table = std::move(path);
  cast.created_table_location = std::move(registry_location);
  cast.created_table_replaces_row = replaces_row;
}

namespace {

unique_ptr<GlobalFunctionData> LanceWriteInitGlobal(ClientContext& context,
                                                    FunctionData& bind_data_p,
                                                    const string& file_path) {
  auto& bind_data = bind_data_p.Cast<LanceWriteBindData>();
  auto state = make_uniq<LanceWriteGlobalState>(bind_data.names, bind_data.types);
  state->sink.BuildSchema(context);

  const LanceResolvedStorageOptions resolved(context, file_path);
  state->cache_key = LanceBuildResolvedPathDatasetCacheKey(resolved.OpenPath(), resolved.Keys(),
                                                           resolved.Values());
  state->open_path = resolved.OpenPath();
  state->option_keys = resolved.Keys();
  state->option_values = resolved.Values();

  state->dataset_existed = LanceStorageLocationHoldsEntries(context, state->open_path);

  const char* const data_storage_version_ptr =
      bind_data.data_storage_version.empty() ? nullptr : bind_data.data_storage_version.c_str();
  state->sink.Open(
      context, state->open_path, bind_data.mode.c_str(), state->option_keys, state->option_values,
      {data_storage_version_ptr, bind_data.normalize_vectors, false},
      {bind_data.max_rows_per_file, bind_data.max_rows_per_group, bind_data.max_bytes_per_file});

  return state;
}

unique_ptr<LocalFunctionData> LanceWriteInitLocal([[maybe_unused]] ExecutionContext& context,
                                                  [[maybe_unused]] FunctionData& data) {
  return make_uniq<LanceWriteLocalState>();
}

void LanceWriteSink(ExecutionContext& context, [[maybe_unused]] FunctionData& data,
                    GlobalFunctionData& gstate_p, [[maybe_unused]] LocalFunctionData& local,
                    DataChunk& input) {
  if (input.size() == 0) {
    return;
  }

  auto& gstate = gstate_p.Cast<LanceWriteGlobalState>();

  gstate.sink.Write(context.client, input);
}

void LanceWriteCombine([[maybe_unused]] ExecutionContext& context,
                       [[maybe_unused]] FunctionData& data,
                       [[maybe_unused]] GlobalFunctionData& global,
                       [[maybe_unused]] LocalFunctionData& local) {}

}

void LanceDropReplacedVersionsAfterWrite(ClientContext& context, const string& dataset_path,
                                         const vector<string>& option_keys,
                                         const vector<string>& option_values) {
  try {
    PrunePreviousLanceVersions(context, dataset_path, option_keys, option_values);
  } catch (const std::exception& error) {
    ::hyleon::testing::LanceWriteWarnReplacedVersionsLeft(context, dataset_path, error);
  }
}

namespace {

void LanceWriteFinalize(ClientContext& context, FunctionData& bind_data_p,
                        GlobalFunctionData& gstate_p) {
  auto& gstate = gstate_p.Cast<LanceWriteGlobalState>();
  if (!gstate.sink.IsOpen()) {
    return;
  }
  auto& bind_data = bind_data_p.Cast<LanceWriteBindData>();

  if (bind_data.replaced_table) {
    UnregisterTable(context, *bind_data.replaced_table);
  }

  auto rc = gstate.sink.Finish();
  if (rc != 0) {
    throw IOException("Failed to finalize Lance dataset write" + LanceFormatErrorSuffix());
  }
  if (!gstate.dataset_existed && bind_data.created_table) {
    auto dataset = LanceOpenResolvedDataset(context, gstate.open_path, gstate.option_keys,
                                            gstate.option_values);
    if (!dataset) {
      throw IOException(LanceSuccessText(
          "Failed to reopen the Lance dataset to initialize MemWAL: " + gstate.open_path,
          LanceErrorText(LanceConsumeLastError())));
    }
    const vector<string> no_primary_key;
    LanceInitializeMemWalForNewTable(dataset.Handle(), no_primary_key);
  }
  if (bind_data.created_table) {
    if (!bind_data.created_table_location.empty()) {
      auto& created = *bind_data.created_table;
      LanceRegistryCatalog registry;
      if (!TryReadLanceRegistryCatalog(context, created.catalog, registry)) {
        throw CatalogException("Catalog \"%s\" is no longer registered in the metadata store",
                               created.catalog);
      }
      ::hyleon::metadata::SchemaInfo schema;
      if (!LanceRegistryFindSchema(registry, created.schema, schema)) {
        throw CatalogException(R"(Schema "%s" is no longer registered in catalog "%s")",
                               created.schema, created.catalog);
      }
      if (bind_data.created_table_replaces_row) {
        const int64_t owner_id = duckdb::hyleon::auth::CurrentRoleId(context).value_or(0);
        ::hyleon::metadata::TableInfo row;
        ::hyleon::metadata::RequireChanged(
            LanceRegistryReplaceTable(registry, schema.id, created.table,
                                      bind_data.created_table_location, string(), row, owner_id),
            ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Create, "table",
                                                 created.table});
      } else {
        const auto dataset_version = LanceDatasetLatestVersion(context, gstate.open_path);
        LanceRecordDdlCreatedTable(context, created.catalog, created.schema, created.table,
                                   bind_data.created_table_location, gstate.open_path,
                                   dataset_version);
      }
    }
    InvalidateTableDefaultsAfterWrite(context, *bind_data.created_table);
  }
  LanceInvalidateDatasetCache(context, gstate.cache_key);

  if (bind_data.prune_previous_versions) {
    LanceDropReplacedVersionsAfterWrite(context, gstate.open_path, gstate.option_keys,
                                        gstate.option_values);
  }
  gstate.finished = true;
}

CopyFunctionExecutionMode LanceWriteExecutionMode(bool preserve_insertion_order,
                                                  [[maybe_unused]] bool use_temporary_file) {
  if (!preserve_insertion_order) {
    return CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
  }
  return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
}

}

void RegisterLanceWrite(ExtensionLoader& loader) {
  CopyFunction function("lance");
  function.extension = "lance";

  function.copy_options = LanceWriteCopyOptions;
  function.copy_to_bind = LanceWriteBind;
  function.copy_to_initialize_global = LanceWriteInitGlobal;
  function.copy_to_initialize_local = LanceWriteInitLocal;
  function.copy_to_sink = LanceWriteSink;
  function.copy_to_combine = LanceWriteCombine;
  function.copy_to_finalize = LanceWriteFinalize;
  function.execution_mode = LanceWriteExecutionMode;

  loader.RegisterFunction(function);
}

}

namespace hyleon::testing {

void LanceWriteWarnReplacedVersionsLeft(::duckdb::ClientContext& context,
                                        const std::string& dataset_path,
                                        const std::exception& error) {
  ::hyleon::common::failure::HyleonRethrowIfFatal(
      error, ::hyleon::common::failure::FailureGranularity::Row);
  DUCKDB_LOG_WARNING(context, "The versions of the replaced Lance dataset %s were left behind: %s",
                     dataset_path, error.what());
}

}
