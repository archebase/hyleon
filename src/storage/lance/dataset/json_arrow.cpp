#include "duckdb/hyleon/storage/lance/dataset/json_arrow.hpp"

#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/table/arrow.hpp"

#include <span>
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::dataset {
namespace {

struct LanceJsonArrow {
  static unique_ptr<ArrowType> GetType([[maybe_unused]] ClientContext& context,
                                       const ArrowSchema& schema,
                                       [[maybe_unused]] const ArrowSchemaMetadata& metadata) {
    const auto format = string(schema.format);
    if (format == "z") {
      return make_uniq<ArrowType>(LogicalType::JSON(),
                                  make_uniq<ArrowStringInfo>(ArrowVariableSizeType::NORMAL));
    }
    if (format == "Z") {
      return make_uniq<ArrowType>(LogicalType::JSON(),
                                  make_uniq<ArrowStringInfo>(ArrowVariableSizeType::SUPER_SIZE));
    }
    if (format == "vz") {
      return make_uniq<ArrowType>(LogicalType::JSON(),
                                  make_uniq<ArrowStringInfo>(ArrowVariableSizeType::VIEW));
    }
    throw InvalidInputException("Arrow extension type \"%s\" not supported for lance.json",
                                format.c_str());
  }

  static void PopulateSchema([[maybe_unused]] DuckDBArrowSchemaHolder& holder, ArrowSchema& schema,
                             [[maybe_unused]] const LogicalType& type,
                             [[maybe_unused]] ClientContext& context,
                             [[maybe_unused]] const ArrowTypeExtension& extension) {
    schema.format = "Z";
  }

  static void ArrowToDuck([[maybe_unused]] ClientContext& context, Vector& source, Vector& result,
                          idx_t count) {
    CopyStrings(source, result, count);
  }

  static void DuckToArrow([[maybe_unused]] ClientContext& context, const Vector& source,
                          Vector& result, idx_t count) {
    CopyStrings(source, result, count);
  }

private:
  static void CopyStrings(const Vector& source, Vector& result, idx_t count) {
    UnifiedVectorFormat format;
    source.ToUnifiedFormat(format);
    const std::span<const string_t> data(UnifiedVectorFormat::GetData<string_t>(format),
                                         STANDARD_VECTOR_SIZE);
    const std::span<string_t> result_data(FlatVector::GetDataMutable<string_t>(result),
                                          STANDARD_VECTOR_SIZE);
    auto& result_validity = FlatVector::ValidityMutable(result);
    for (idx_t i = 0; i < count; i++) {
      const auto index = format.sel->get_index(i);
      if (!format.validity.RowIsValid(index)) {
        result_validity.SetInvalid(i);
        continue;
      }
      result_data[i] = StringVector::AddString(result, data[index]);
    }
  }
};

}

void RegisterLanceJsonArrow(DBConfig& config) {
  config.RegisterArrowExtension(
      {"lance.json", &LanceJsonArrow::PopulateSchema, &LanceJsonArrow::GetType,
       make_shared_ptr<ArrowTypeExtensionData>(LogicalType::JSON(), LogicalType::BLOB,
                                               LanceJsonArrow::ArrowToDuck,
                                               LanceJsonArrow::DuckToArrow)});
}

}
