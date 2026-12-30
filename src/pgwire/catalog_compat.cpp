#include "pgwire/catalog_compat.hpp"
#include "catalog_internal.hpp"
#include "json_compat.hpp"
#include "numeric_quotient.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/internal_catalog.hpp"
#include "pgwire/internal_names.hpp"
#include "pgwire/pg_settings_catalog.hpp"
#include "pgwire/pg_system_views.hpp"
#include "pgwire/sql_quote.hpp"
#include "pgwire/types.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <duckdb/common/constants.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/types.hpp>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

namespace hyleon::pgwire {

namespace {

void ResolveBareNumeric(duckdb::ResolveScalarFunctionTypesInput& input) {
  const auto& source = input.GetArgumentType(0);
  auto target = duckdb::LogicalType::DECIMAL(18, 3);
  switch (source.id()) {
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
      target = duckdb::LogicalType::DECIMAL(38, 0);
      break;
    case duckdb::LogicalTypeId::DECIMAL:
      target = source;
      break;
    default:
      break;
  }
  input.GetBoundFunction().GetArguments()[0] = target;
  input.GetBoundFunction().SetReturnType(target);
}

void CreateBareNumeric(duckdb::CatalogTransaction transaction,
                       [[maybe_unused]] duckdb::SchemaCatalogEntry& schema) {
  duckdb::ScalarFunction function(duckdb::Identifier("__hyleon_numeric"),
                                  {duckdb::LogicalType::ANY}, duckdb::LogicalType::DECIMAL(18, 3),
                                  duckdb::ScalarFunction::NopFunction);
  function.SetResolveTypesCallback(ResolveBareNumeric);
  duckdb::CreateScalarFunctionInfo info(function);
  hyleon::internal::RegisterHelperFunction(*transaction.db, info, "__hyleon_numeric");
}

void CreatePgCatalogType(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema,
                         const std::string& name, duckdb::LogicalType type) {
  duckdb::CreateTypeInfo info(name, std::move(type));
  PrepareInternalEntry(info, schema, name);
  schema.CreateType(transaction, info);
}

void CreatePgCatalogParsedMacro(duckdb::CatalogTransaction transaction,
                                duckdb::SchemaCatalogEntry& schema, const std::string& name,
                                const std::string& definition) {
  const std::string qualified = hyleon::internal::QualifyHelperSql(definition);
  auto parser = duckdb::Parser::GetBuiltinParser();
  parser.ParseQuery("CREATE MACRO __dummy__" + qualified);
  if (parser.statements.size() != 1 ||
      parser.statements[0]->type != duckdb::StatementType::CREATE_STATEMENT) {
    throw std::runtime_error("could not parse the definition of " + name);
  }
  auto& statement = parser.statements[0]->Cast<duckdb::CreateStatement>();
  auto info = duckdb::unique_ptr_cast<duckdb::CreateInfo, duckdb::CreateMacroInfo>(
      std::move(statement.info));
  if (hyleon::internal::IsHelperName(name)) {
    hyleon::internal::RegisterHelperFunction(*transaction.db, *info, name);
    return;
  }
  PrepareInternalEntry(*info, schema, name);
  schema.CreateFunction(transaction, *info);
}

std::string PgDataTypeName(const duckdb::LogicalType& type) {
  if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
    return "ARRAY";
  }
  const PgType mapped = MapLogicalType(type);
  return std::string(PgTypeName(mapped.oid));
}

const std::vector<duckdb::LogicalType>& PgMappedColumnTypes() {
  static const std::vector<duckdb::LogicalType> column_types = {
      duckdb::LogicalType::BOOLEAN,
      duckdb::LogicalType::TINYINT,
      duckdb::LogicalType::SMALLINT,
      duckdb::LogicalType::UTINYINT,
      duckdb::LogicalType::INTEGER,
      duckdb::LogicalType::USMALLINT,
      duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::UINTEGER,
      duckdb::LogicalType::UBIGINT,
      duckdb::LogicalType::HUGEINT,
      duckdb::LogicalType::UHUGEINT,
      duckdb::LogicalType::BIGNUM,
      duckdb::LogicalType::FLOAT,
      duckdb::LogicalType::DOUBLE,
      duckdb::LogicalType::DECIMAL(18, 3),
      duckdb::LogicalType::DATE,
      duckdb::LogicalType::TIME,
      duckdb::LogicalType::TIME_NS,
      duckdb::LogicalType::TIME_TZ,
      duckdb::LogicalType::TIMESTAMP,
      duckdb::LogicalType::TIMESTAMP_S,
      duckdb::LogicalType::TIMESTAMP_MS,
      duckdb::LogicalType::TIMESTAMP_NS,
      duckdb::LogicalType::TIMESTAMP_TZ,
      duckdb::LogicalType::TIMESTAMP_TZ_NS,
      duckdb::LogicalType::INTERVAL,
      duckdb::LogicalType::VARCHAR,
      duckdb::LogicalType::BLOB,
      duckdb::LogicalType::UUID,
      duckdb::LogicalType::LIST(duckdb::LogicalType::INTEGER),
      duckdb::LogicalType::ARRAY(duckdb::LogicalType::INTEGER, 3),
  };
  return column_types;
}

template <typename Value>
std::string PgTypeCaseExpression(Value value) {
  std::string expression = "CASE data_type_id";
  for (const auto& type : PgMappedColumnTypes()) {
    expression += " WHEN " + std::to_string(static_cast<int>(type.id())) + " THEN " + value(type);
  }
  expression += " ELSE " + value(duckdb::LogicalType()) + " END";
  return expression;
}

std::string ArrayDataTypeCase(const std::function<std::string(const duckdb::LogicalType&)>& value,
                              const char* fallback) {
  std::string expression = "CASE ";
  for (const auto& type : PgMappedColumnTypes()) {
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    if (type.id() == duckdb::LogicalTypeId::DECIMAL) {
      expression += "WHEN data_type LIKE 'DECIMAL%[%' THEN " + value(type) + " ";
      continue;
    }
    expression += "WHEN data_type LIKE '" + type.ToString() + "[%' THEN " + value(type) + " ";
  }
  expression += "WHEN data_type LIKE 'JSON[%' THEN " + value(duckdb::LogicalType::JSON()) + " ";
  expression += "ELSE ";
  expression += fallback;
  expression += " END";
  return expression;
}

std::string PgArrayElementOidValue(const duckdb::LogicalType& type) {
  return std::to_string(ArrayOidFor(MapLogicalType(type).oid));
}

std::string PgArrayElementNameValue(const duckdb::LogicalType& type) {
  const auto* pg_type = FindPgOidType(MapLogicalType(type).oid);
  const std::string binary_name = pg_type == nullptr || pg_type->binary_name == nullptr
                                      ? std::string("varchar")
                                      : std::string(pg_type->binary_name);
  return "'" + binary_name + "[]'";
}

std::string ArrayTypeIdInList() {
  return "data_type_id IN (" + std::to_string(static_cast<int>(duckdb::LogicalTypeId::LIST)) +
         ", " + std::to_string(static_cast<int>(duckdb::LogicalTypeId::ARRAY)) + ")";
}

std::string ScalarTypeOidExpression() {
  return PgTypeCaseExpression([](const duckdb::LogicalType& type) {
    if (type.id() == duckdb::LogicalTypeId::VARCHAR) {
      return "CASE WHEN data_type = 'JSON' THEN " +
             std::to_string(MapLogicalType(duckdb::LogicalType::JSON()).oid) + " ELSE " +
             std::to_string(MapLogicalType(type).oid) + " END";
    }
    return std::to_string(MapLogicalType(type).oid);
  });
}

std::string PgTypeOidExpression() {
  return "CASE WHEN " + ArrayTypeIdInList() + " THEN " +
         ArrayDataTypeCase(PgArrayElementOidValue, "1015") + " ELSE " + ScalarTypeOidExpression() +
         " END";
}

std::string PgTypeLengthExpression() {
  return PgTypeCaseExpression(
      [](const duckdb::LogicalType& type) { return std::to_string(MapLogicalType(type).size); });
}

std::string DecimalArrayModifierExpression() {
  const std::string pattern = "'DECIMAL\\(([0-9]+),([0-9]+)\\)'";
  const std::string width = "CAST(regexp_extract(data_type, " + pattern + ", 1) AS INTEGER)";
  const std::string scale = "CAST(regexp_extract(data_type, " + pattern + ", 2) AS INTEGER)";
  return "CASE WHEN data_type LIKE 'DECIMAL%' THEN (((" + width + ") << 16) | (" + scale +
         ")) + 4 ELSE -1 END";
}

std::string PgTypeModifierExpression() {
  return PgTypeCaseExpression([](const duckdb::LogicalType& type) {
    if (type.id() == duckdb::LogicalTypeId::DECIMAL) {
      return std::string("((numeric_precision << 16) | numeric_scale) + 4");
    }
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      return DecimalArrayModifierExpression();
    }
    return std::to_string(MapLogicalType(type).modifier);
  });
}

struct PgTypeAttributes {
  uint32_t oid;
  int16_t length;
  bool by_value;
  char alignment;
  char storage;
};

constexpr std::array<PgTypeAttributes, 45> kPgTypeAttributes = {{
    {16, 1, true, 'c', 'p'},     {17, -1, false, 'i', 'x'},   {19, 64, false, 'c', 'p'},
    {20, 8, true, 'd', 'p'},     {21, 2, true, 's', 'p'},     {23, 4, true, 'i', 'p'},
    {25, -1, false, 'i', 'x'},   {26, 4, true, 'i', 'p'},     {114, -1, false, 'i', 'x'},
    {199, -1, false, 'i', 'x'},  {700, 4, true, 'i', 'p'},    {701, 8, true, 'd', 'p'},
    {1000, -1, false, 'i', 'x'}, {1001, -1, false, 'i', 'x'}, {1003, -1, false, 'i', 'x'},
    {1005, -1, false, 'i', 'x'}, {1007, -1, false, 'i', 'x'}, {1009, -1, false, 'i', 'x'},
    {1014, -1, false, 'i', 'x'}, {1015, -1, false, 'i', 'x'}, {1016, -1, false, 'd', 'x'},
    {1021, -1, false, 'i', 'x'}, {1022, -1, false, 'd', 'x'}, {1028, -1, false, 'i', 'x'},
    {1042, -1, false, 'i', 'x'}, {1043, -1, false, 'i', 'x'}, {1082, 4, true, 'i', 'p'},
    {1083, 8, true, 'd', 'p'},   {1114, 8, true, 'd', 'p'},   {1115, -1, false, 'd', 'x'},
    {1182, -1, false, 'i', 'x'}, {1183, -1, false, 'd', 'x'}, {1184, 8, true, 'd', 'p'},
    {1185, -1, false, 'd', 'x'}, {1186, 16, false, 'd', 'p'}, {1187, -1, false, 'd', 'x'},
    {1231, -1, false, 'i', 'x'}, {1266, 12, false, 'd', 'p'}, {1270, -1, false, 'd', 'x'},
    {1560, -1, false, 'i', 'x'}, {1700, -1, false, 'i', 'm'}, {2950, 16, false, 'c', 'p'},
    {2951, -1, false, 'i', 'x'}, {3802, -1, false, 'i', 'x'}, {3807, -1, false, 'i', 'x'},
}};

template <typename Value>
std::string PgTypeAttributeExpression(std::string_view subject, Value value, const char* fallback) {
  std::string expression = "CASE " + std::string(subject);
  for (const auto& attributes : kPgTypeAttributes) {
    expression += " WHEN " + std::to_string(attributes.oid) + " THEN " + value(attributes);
  }
  expression += " ELSE " + std::string(fallback) + " END";
  return expression;
}

std::string PgTypeAttributeCharExpression(std::string_view subject, char PgTypeAttributes::*member,
                                          const char* fallback) {
  return PgTypeAttributeExpression(
      subject,
      [member](const PgTypeAttributes& attributes) {
        return duckdb::SQLString(std::string(1, attributes.*member));
      },
      fallback);
}

std::string PgTypeByValueExpression(std::string_view subject, const char* fallback) {
  return PgTypeAttributeExpression(
      subject,
      [](const PgTypeAttributes& attributes) {
        return std::string(hyleon::pgwire::BoolText(attributes.by_value));
      },
      fallback);
}

std::string PgTypeStorageExpression(std::string_view subject, const char* fallback) {
  return PgTypeAttributeCharExpression(subject, &PgTypeAttributes::storage, fallback);
}

std::string PgTypeAlignmentExpression(std::string_view subject, const char* fallback) {
  return PgTypeAttributeCharExpression(subject, &PgTypeAttributes::alignment, fallback);
}

std::string PgFormatTypeModifierCases() {
  std::vector<uint32_t> seen;
  std::string cases;
  const auto add = [&](uint32_t oid, std::string_view decoration) {
    if (oid == 0 || decoration.empty()) {
      return;
    }
    if (std::find(seen.begin(), seen.end(), oid) != seen.end()) {
      return;
    }
    seen.push_back(oid);
    cases += " WHEN " + std::to_string(oid) + " THEN " + std::string(decoration);
  };
  for (const auto& type : PgMappedColumnTypes()) {
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    const uint32_t oid = MapLogicalType(type).oid;
    const uint32_t array_oid = ArrayOidFor(oid);
    switch (type.id()) {
      case duckdb::LogicalTypeId::VARCHAR:
        add(oid, "'(' || CAST(typemod - 4 AS VARCHAR) || ')'");
        add(array_oid, "'(' || CAST(typemod - 4 AS VARCHAR) || ')'");
        break;
      case duckdb::LogicalTypeId::TIMESTAMP:
      case duckdb::LogicalTypeId::TIMESTAMP_TZ:
      case duckdb::LogicalTypeId::TIME:
      case duckdb::LogicalTypeId::TIME_TZ:
        add(oid, "'(' || CAST(typemod AS VARCHAR) || ')'");
        add(array_oid, "'(' || CAST(typemod AS VARCHAR) || ')'");
        break;
      case duckdb::LogicalTypeId::DECIMAL:
        // A decimal's typemod packs precision in the high 16 bits and scale in the
        // low 16 bits, the layout PostgreSQL's numeric(typemod) uses. Both the
        // numeric OID and its numeric[] array OID carry that same packed field;
        // every other array type has either no typemod or one with a different
        // meaning (interval), and a scalar type without a packed field carries no
        // modifier at all.
        add(oid, "concat('(', ((typemod - 4) >> 16), ',', ((typemod - 4) & 65535), ')')");
        add(array_oid, "concat('(', ((typemod - 4) >> 16), ',', ((typemod - 4) & 65535), ')')");
        break;
      default:
        // No typemod: every scalar OID not named above, and its array OID, keeps
        // the bare name and the '[]' suffix.
        break;
    }
  }
  return cases;
}

std::string PgFormatTypeDefinition() {
  std::vector<uint32_t> seen;
  std::string names = "CASE value_oid";
  std::string array_suffixes = "CASE value_oid";
  const auto add_array_suffix = [&](uint32_t array_oid) {
    array_suffixes += " WHEN " + std::to_string(array_oid) + " THEN '[]'";
  };
  for (const auto& type : PgMappedColumnTypes()) {
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    const uint32_t oid = MapLogicalType(type).oid;
    if (oid == 0) {
      continue;
    }
    const PgOidType* const pg_type = FindPgOidType(oid);
    const std::string name = pg_type == nullptr || pg_type->binary_name == nullptr
                                 ? std::string("varchar")
                                 : std::string(pg_type->binary_name);
    if (std::find(seen.begin(), seen.end(), oid) == seen.end()) {
      seen.push_back(oid);
      names += " WHEN " + std::to_string(oid) + " THEN " + duckdb::SQLString(name);
    }
    const uint32_t array_oid = ArrayOidFor(oid);
    if (array_oid == 0 || std::find(seen.begin(), seen.end(), array_oid) != seen.end()) {
      continue;
    }
    seen.push_back(array_oid);
    names += " WHEN " + std::to_string(array_oid) + " THEN " + duckdb::SQLString(name);
    add_array_suffix(array_oid);
  }
  names += " WHEN " + std::to_string(pg_oid::JSONB) + " THEN 'jsonb'";
  names += " WHEN " + std::to_string(ArrayOidFor(pg_oid::JSONB)) + " THEN 'jsonb'";
  add_array_suffix(ArrayOidFor(pg_oid::JSONB));
  names +=
      " ELSE coalesce((SELECT types.type_name FROM duckdb_types() AS types WHERE "
      "types.type_oid = value_oid LIMIT 1), '') END";
  array_suffixes += " ELSE '' END";
  const std::string decoration = "CASE value_oid" + PgFormatTypeModifierCases() + " ELSE '' END";
  return "(value_oid, typemod) AS " + names + " || CASE WHEN typemod > 0 THEN " + decoration +
         " ELSE '' END || " + array_suffixes;
}

std::string PgQuoteIdentDefinition() {
  std::string quoted;
  AppendDoubleQuoted("\"", quoted);
  const std::string quote = quoted.substr(0, 1);
  const std::string doubled = quoted.substr(1, quoted.size() - 2);
  return "(identifier) AS CASE WHEN identifier IS NULL THEN NULL::VARCHAR ELSE " +
         duckdb::SQLString(quote) + " || replace(CAST(identifier AS VARCHAR), " +
         duckdb::SQLString(quote) + ", " + duckdb::SQLString(doubled) + ") || " +
         duckdb::SQLString(quote) + " END";
}

std::string ScalarDataTypeExpression() {
  std::string expression = "CASE data_type_id";
  for (const auto& type : PgMappedColumnTypes()) {
    expression += " WHEN " + std::to_string(static_cast<int>(type.id())) + " THEN ";
    if (type.id() == duckdb::LogicalTypeId::TIMESTAMP ||
        type.id() == duckdb::LogicalTypeId::TIMESTAMP_SEC ||
        type.id() == duckdb::LogicalTypeId::TIMESTAMP_MS ||
        type.id() == duckdb::LogicalTypeId::TIMESTAMP_NS) {
      expression += "'timestamp without time zone'";
      continue;
    }
    if (type.id() == duckdb::LogicalTypeId::TIMESTAMP_TZ ||
        type.id() == duckdb::LogicalTypeId::TIMESTAMP_TZ_NS) {
      expression += "'timestamp with time zone'";
      continue;
    }
    if (type.id() == duckdb::LogicalTypeId::TIME || type.id() == duckdb::LogicalTypeId::TIME_NS) {
      expression += "'time without time zone'";
      continue;
    }
    if (type.id() == duckdb::LogicalTypeId::TIME_TZ) {
      expression += "'time with time zone'";
      continue;
    }
    if (type.id() == duckdb::LogicalTypeId::VARCHAR) {
      expression += "CASE WHEN data_type = 'JSON' THEN ";
      expression += duckdb::SQLString(PgDataTypeName(duckdb::LogicalType::JSON()));
      expression += " ELSE ";
      expression += duckdb::SQLString(PgDataTypeName(type));
      expression += " END";
      continue;
    }
    expression += duckdb::SQLString(PgDataTypeName(type));
  }
  expression += " WHEN " + std::to_string(static_cast<int>(duckdb::LogicalTypeId::ENUM)) +
                " THEN 'USER-DEFINED'";
  expression += " ELSE ";
  expression += duckdb::SQLString(PgDataTypeName(duckdb::LogicalType()));
  expression += " END";
  return expression;
}

std::string PgDataTypeExpression() {
  return "CASE WHEN " + ArrayTypeIdInList() + " THEN " +
         ArrayDataTypeCase(PgArrayElementNameValue, "'varchar[]'") + " ELSE " +
         ScalarDataTypeExpression() + " END";
}

std::string ScalarTypeIdInList() {
  std::string ids;
  for (const auto& type : PgMappedColumnTypes()) {
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    if (!ids.empty()) {
      ids += ", ";
    }
    ids += std::to_string(static_cast<int>(type.id()));
  }
  return "data_type_id IN (" + ids + ")";
}

std::string PgUdtCatalogExpression() {
  return "CASE WHEN (" + ScalarTypeIdInList() +
         ") OR data_type_id = " + std::to_string(static_cast<int>(duckdb::LogicalTypeId::ENUM)) +
         " THEN current_database() ELSE NULL::VARCHAR END";
}

std::string PgUdtSchemaExpression() {
  return "CASE WHEN data_type_id = " +
         std::to_string(static_cast<int>(duckdb::LogicalTypeId::ENUM)) +
         " THEN coalesce(enum_types.enum_schema, current_schema())"
         " WHEN " +
         ScalarTypeIdInList() + " THEN 'pg_catalog' ELSE NULL::VARCHAR END";
}

std::string PgUdtNameExpression() {
  std::string expression = "CASE data_type_id";
  for (const auto& type : PgMappedColumnTypes()) {
    if (type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    const PgOidType* const pg_type = FindPgOidType(MapLogicalType(type).oid);
    const std::string name = pg_type == nullptr || pg_type->binary_name == nullptr
                                 ? std::string("varchar")
                                 : std::string(pg_type->binary_name);
    expression += " WHEN " + std::to_string(static_cast<int>(type.id())) + " THEN ";
    if (type.id() == duckdb::LogicalTypeId::VARCHAR) {
      expression +=
          "CASE WHEN data_type = 'JSON' THEN 'json' ELSE " + duckdb::SQLString(name) + " END";
    } else {
      expression += duckdb::SQLString(name);
    }
  }
  expression += " WHEN " + std::to_string(static_cast<int>(duckdb::LogicalTypeId::ENUM)) +
                " THEN coalesce(enum_types.enum_type_name, regexp_replace(columns.data_type, "
                "'^.*\\.', ''))";
  expression += " ELSE NULL::VARCHAR END";
  return expression;
}

constexpr const char* kInformationSchemaColumnsSelectPrefix =
    "SELECT database_name table_catalog, schema_name table_schema, table_name, column_name, "
    "column_index ordinal_position, column_default, "
    "CASE WHEN is_nullable THEN 'YES' ELSE 'NO' END is_nullable, ";

constexpr const char* kInformationSchemaColumnsSelectSuffix =
    " data_type, character_maximum_length, NULL::INT character_octet_length, numeric_precision, "
    "numeric_precision_radix, numeric_scale, NULL::INT datetime_precision, "
    "NULL::VARCHAR interval_type, NULL::INT interval_precision, "
    "NULL::VARCHAR character_set_catalog, NULL::VARCHAR character_set_schema, "
    "NULL::VARCHAR character_set_name, NULL::VARCHAR collation_catalog, "
    "NULL::VARCHAR collation_schema, NULL::VARCHAR collation_name, NULL::VARCHAR "
    "domain_catalog, NULL::VARCHAR domain_schema, NULL::VARCHAR domain_name, NULL::VARCHAR "
    "udt_catalog, NULL::VARCHAR udt_schema, NULL::VARCHAR udt_name, NULL::VARCHAR "
    "scope_catalog, NULL::VARCHAR scope_schema, NULL::VARCHAR scope_name, "
    "NULL::BIGINT maximum_cardinality, NULL::VARCHAR dtd_identifier, "
    "NULL::BOOL is_self_referencing, NULL::BOOL is_identity, NULL::VARCHAR "
    "identity_generation, NULL::VARCHAR identity_start, NULL::VARCHAR identity_increment, "
    "NULL::VARCHAR identity_maximum, NULL::VARCHAR identity_minimum, NULL::BOOL identity_cycle, "
    "CASE WHEN is_generated THEN 'ALWAYS' ELSE 'NEVER' END is_generated, generation_expression, "
    "NULL::BOOL is_updatable, comment AS column_comment FROM duckdb_columns "
    "WHERE database_name = current_database()";

std::string InformationSchemaColumnsSelect() {
  std::string suffix = kInformationSchemaColumnsSelectSuffix;
  const std::string placeholder =
      "NULL::VARCHAR udt_catalog, NULL::VARCHAR udt_schema, NULL::VARCHAR udt_name";
  const std::string replacement = PgUdtCatalogExpression() + " AS udt_catalog, " +
                                  PgUdtSchemaExpression() + " AS udt_schema, " +
                                  PgUdtNameExpression() + " AS udt_name";
  const auto position = suffix.find(placeholder);
  if (position != std::string::npos) {
    suffix.replace(position, placeholder.size(), replacement);
  }
  const auto from = suffix.find("FROM duckdb_columns WHERE");
  if (from != std::string::npos) {
    suffix.replace(from, std::string("FROM duckdb_columns WHERE").size(),
                   "FROM duckdb_columns() AS columns LEFT JOIN enum_map AS enum_types ON "
                   "enum_types.enum_data_type = columns.data_type WHERE");
  }
  return "WITH enum_map AS (SELECT enum_data_type, schema_name AS enum_schema, type_name AS "
         "enum_type_name FROM (SELECT "
         "'ENUM(' || array_to_string(list_transform(labels, lambda label: '''' || "
         "replace(label, '''', '''''') || ''''), ', ') || ')' AS enum_data_type, schema_name, "
         "type_name, row_number() OVER (PARTITION BY 'ENUM(' || array_to_string(list_transform("
         "labels, lambda label: '''' || replace(label, '''', '''''') || ''''), ', ') || ')' "
         "ORDER BY CASE WHEN schema_name = current_schema() THEN 0 ELSE 1 END, type_oid) AS "
         "rank FROM duckdb_types() WHERE logical_type = 'ENUM' AND type_name <> 'enum') AS "
         "ranked WHERE rank = 1) " +
         std::string(kInformationSchemaColumnsSelectPrefix) + PgDataTypeExpression() + suffix;
}

struct ScalarMacroEntry {
  const char* name;
  const char* definition;
};

constexpr std::array<ScalarMacroEntry, 24> kScalarMacros = {{
    {"pg_get_function_result",
     "(function_oid) AS (SELECT coalesce(format_pg_type(trim(string_split(prorettype, '(')[1]), "
     "prorettype), '') FROM pg_catalog.pg_proc WHERE pg_catalog.pg_proc.oid = function_oid "
     "LIMIT 1)"},
    {"pg_get_function_arguments",
     "(function_oid) AS (SELECT coalesce(array_to_string(list_transform(proargtypes, lambda "
     "argument_type, argument_index: CASE WHEN coalesce(proargnames[argument_index], '') = '' THEN "
     "argument_type ELSE proargnames[argument_index] || ' ' || argument_type END), ', '), '') "
     "FROM pg_catalog.pg_proc WHERE pg_catalog.pg_proc.oid = function_oid LIMIT 1)"},
    {"pg_get_functiondef",
     "(function_oid) AS (SELECT coalesce(macro_definition, '') FROM duckdb_functions() AS f "
     "WHERE f.function_oid = function_oid LIMIT 1)"},
    {"pg_get_viewdef",
     "(view_oid, pretty := true) AS (SELECT regexp_replace(sql, '^CREATE (OR REPLACE )?VIEW "
     ".*? AS ', '') FROM duckdb_views() AS v WHERE v.view_oid = view_oid LIMIT 1)"},
    {"pg_get_expr", "(pg_node_tree, relation_oid, pretty := false) AS pg_node_tree"},
    {"pg_get_statisticsobjdef_columns", "(oid) AS ''"},
    {"pg_tablespace_location", "(oid) AS ''"},
    {"pg_char_to_encoding", "(encoding_name) AS 6"},
    {"getdatabaseencoding", "() AS 'UTF8'"},
    {"format", "(format_string, first, second) AS printf(format_string, first, second)"},
    {"current_setting",
     "(setting_name) AS (SELECT value FROM duckdb_settings() WHERE name = setting_name LIMIT 1)"},
    {"set_config",
     "(setting_name, new_value, is_local := false) AS CASE WHEN lower(setting_name) = 'jit' "
     "THEN new_value ELSE error('unrecognized configuration parameter \"' || setting_name || "
     "'\"') END"},
    {"pg_size_pretty", "(bytes) AS format_bytes(CAST(bytes AS BIGINT))"},
    {"pg_describe_object", "(classid, objid, objsubid) AS ''"},
    {"pg_relation_is_publishable", "(oid) AS false"},
    {"pg_statistics_obj_is_visible", "(oid) AS true"},
    {"array_length", "(arr, dim) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_length(arr, dim)"},
    {"array_upper", "(arr, dim) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_length(arr, dim)"},
    {"array_remove", "(arr, element) AS list_filter(arr, lambda x: x <> element)"},
    {"pg_partition_ancestors", "(relation) AS CAST(relation AS BIGINT)"},
    {"pg_encoding_to_char", "(encoding) AS 'UTF8'"},
    {"array_to_string",
     "(arr, sep) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_to_string(arr, sep)"},
    {"to_char",
     "(value, fmt) AS CASE WHEN value IS NULL OR fmt IS NULL THEN NULL::VARCHAR "
     "WHEN fmt = 'YYYY-MM-DD' THEN strftime(value, '%Y-%m-%d') "
     "ELSE error('PostgreSQL to_char format is not supported: ' || fmt) END"},
    {"__hyleon_integral_numeric",
     "(input) AS CASE WHEN input IS NULL THEN NULL::DECIMAL(38,0) "
     "WHEN regexp_full_match(CAST(input AS VARCHAR), '[+-]?[0-9]{1,38}') "
     "THEN CAST(input AS DECIMAL(38,0)) "
     "ELSE error('PG numeric difference requires bounded integral text') END"},
}};

struct OidAliasTypeEntry {
  const char* name;
  duckdb::LogicalTypeId type;
};

constexpr std::array<OidAliasTypeEntry, 8> kOidAliasTypes = {{
    {"text", duckdb::LogicalTypeId::VARCHAR},
    {"int2", duckdb::LogicalTypeId::SMALLINT},
    {"oid", duckdb::LogicalTypeId::BIGINT},
    {"regclass", duckdb::LogicalTypeId::BIGINT},
    {"regtype", duckdb::LogicalTypeId::BIGINT},
    {"regproc", duckdb::LogicalTypeId::BIGINT},
    {"regprocedure", duckdb::LogicalTypeId::BIGINT},
    {"regnamespace", duckdb::LogicalTypeId::BIGINT},
}};

struct TableMacroEntry {
  const char* name;
  const char* definition;
};

constexpr std::array<TableMacroEntry, 3> kTableMacros = {{
    {"generate_series",
     "(start, stop) AS TABLE SELECT i AS s FROM main.generate_series(start, stop) AS t(i)"},
    {"pg_partition_tree",
     "(oid) AS TABLE SELECT NULL::BIGINT AS relid, NULL::BIGINT AS parentrelid, "
     "NULL::BOOLEAN AS isleaf, NULL::INTEGER AS level WHERE false"},
    {"unnest", "(arr) AS TABLE SELECT main.unnest(arr)"},
}};

constexpr const char* kTableRegistryJoin =
    "(SELECT catalog_name AS join_catalog, schema_name AS join_schema, "
    "object_name AS join_table, object_id AS join_id, location AS join_location, "
    "owner_id AS join_owner_id, acl AS join_acl, "
    "state AS join_state, dataset_version AS join_dataset_version, "
    "purge_started_at AS join_purge_started_at "
    "FROM pg_catalog.__hyleon_relation_registry WHERE object_type = 'table')";

constexpr const char* kColumnRegistryJoin =
    "(SELECT catalog_name AS join_catalog, schema_name AS join_schema, "
    "object_name AS join_table, object_id AS join_id "
    "FROM pg_catalog.__hyleon_relation_registry WHERE object_type = 'table')";

std::string PgClassSelect() {
  const std::string table_oid =
      "coalesce(" + RegistryOidExpression("relations.join_id") + ", table_oid)";
  const std::string table_source =
      std::string("duckdb_tables() LEFT JOIN ") + kTableRegistryJoin +
      " relations ON relations.join_catalog = duckdb_tables.database_name AND "
      "relations.join_schema = duckdb_tables.schema_name AND "
      "relations.join_table = duckdb_tables.table_name "
      "WHERE duckdb_tables.database_name = current_database()";
  const std::string reloptions =
      "CASE WHEN relations.join_location IS NULL THEN NULL ELSE ['location=' || "
      "relations.join_location] END";
  return "SELECT " + table_oid +
         " oid, table_name relname, schema_oid relnamespace, "
         "0 reltype, 0 reloftype, coalesce(relations.join_owner_id, 1::BIGINT) relowner, 1 relam, "
         "0 relfilenode, 0 reltablespace, 0 relpages, "
         "CASE WHEN relations.join_id IS NULL THEN estimated_size::real ELSE "
         "CAST(__hyleon_relation_rows(" +
         table_oid +
         ", current_database()) AS DOUBLE) END reltuples, "
         "0 relallvisible, 0 reltoastrelid, "
         "(index_count > 0 OR __hyleon_relation_has_index(" +
         table_oid +
         ")) relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end relpersistence, 'r' "
         "relkind, column_count relnatts, check_constraint_count relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'd' relreplident, "
         "false relispartition, 0 relrewrite, 0 relfrozenxid, NULL relminmxid, relations.join_acl "
         "relacl, " +
         reloptions +
         " reloptions, NULL relpartbound, "
         "coalesce(relations.join_state, 'live') state, "
         "relations.join_location location, CASE WHEN relations.join_id IS NULL THEN "
         "__hyleon_relation_version(" +
         table_oid +
         ", current_database()) ELSE relations.join_dataset_version END "
         "dataset_version, __hyleon_relation_fragments(" +
         table_oid + ", current_database()) fragments, __hyleon_relation_size_bytes(" + table_oid +
         ", current_database()) disk_bytes, relations.join_purge_started_at purge_started_at, "
         "__hyleon_relation_fragments_json(" +
         table_oid +
         ", current_database()) fragments_json "
         "FROM " +
         table_source +
         " UNION ALL SELECT view_oid oid, view_name relname, schema_oid relnamespace, 0 reltype, "
         "0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 reltablespace, 0 relpages, "
         "0 reltuples, 0 relallvisible, 0 reltoastrelid, false relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end relpersistence, "
         "'v' relkind, column_count relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL dataset_version, "
         "NULL fragments, NULL disk_bytes, NULL purge_started_at, NULL fragments_json "
         "FROM duckdb_views() WHERE database_name = current_database() "
         "UNION ALL SELECT sequence_oid oid, sequence_name relname, schema_oid relnamespace, "
         "0 reltype, 0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 reltablespace, "
         "0 relpages, 0 reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, "
         "case when temporary then 't' else 'p' end relpersistence, 'S' relkind, "
         "0 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, "
         "false relispartition, 0 relrewrite, 0 relfrozenxid, NULL relminmxid, "
         "NULL relacl, NULL reloptions, NULL relpartbound, 'live' state, NULL location, "
         "NULL dataset_version, NULL fragments, NULL disk_bytes, NULL purge_started_at, "
         "NULL fragments_json "
         "FROM duckdb_sequences() WHERE database_name = current_database() "
         "UNION ALL SELECT registry_indexes.indexrelid oid, registry_indexes.index_name relname, "
         "(SELECT tables.schema_oid FROM duckdb_tables() AS tables JOIN "
         "pg_catalog.__hyleon_relation_registry AS relations ON relations.object_type = 'table' "
         "AND relations.catalog_name = tables.database_name AND relations.schema_name = "
         "tables.schema_name AND relations.object_name = tables.table_name "
         "AND tables.database_name = current_database() WHERE "
         "relations.object_id = registry_indexes.table_id LIMIT 1) relnamespace, "
         "0 reltype, 0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 reltablespace, "
         "0 relpages, NULL reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, 'p' relpersistence, 'i' relkind, "
         "1 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL dataset_version, "
         "NULL fragments, registry_indexes.size_bytes disk_bytes, NULL purge_started_at, "
         "NULL fragments_json "
         "FROM pg_catalog.__hyleon_index_registry AS registry_indexes "
         "WHERE registry_indexes.catalog_name = current_database()";
}

std::string PgConstraintSelect() {
  const std::string table_oid =
      "coalesce(__hyleon_table_oid(constraints.database_name, constraints.schema_name, "
      "constraints.table_name), constraints.table_oid)";
  const std::string referenced_oid =
      "CASE WHEN constraints.constraint_type = 'FOREIGN KEY' THEN "
      "coalesce(__hyleon_table_oid(constraints.database_name, constraints.schema_name, "
      "constraints.referenced_table), referenced_tables.table_oid) ELSE 0 END";
  const std::string confkey =
      "CASE WHEN constraints.constraint_type = 'FOREIGN KEY' THEN CAST(list_transform("
      "constraints.referenced_column_names, lambda column_name: CAST(list_position("
      "parent_columns.column_names, column_name) AS SMALLINT)) AS SMALLINT[]) "
      "ELSE NULL::SMALLINT[] END";
  return "SELECT row_number() OVER (ORDER BY constraints.database_name, "
         "constraints.schema_name, constraints.table_name, constraints.constraint_index)::BIGINT "
         "AS oid, constraints.constraint_name AS conname, constraints.schema_oid AS connamespace, "
         "CASE constraints.constraint_type WHEN 'PRIMARY KEY' THEN 'p' WHEN 'UNIQUE' THEN 'u' "
         "WHEN 'FOREIGN KEY' THEN 'f' ELSE 'c' END AS contype, false AS condeferrable, "
         "false AS condeferred, "
         "true AS convalidated, " +
         table_oid +
         " AS conrelid, 0::BIGINT AS contypid, 0::BIGINT AS conindid, 0::BIGINT AS conparentid, " +
         referenced_oid +
         " AS confrelid, CASE WHEN constraints.constraint_type = 'FOREIGN KEY' "
         "THEN 'a' ELSE NULL END AS confupdtype, CASE WHEN constraints.constraint_type = "
         "'FOREIGN KEY' THEN 'a' ELSE NULL END AS confdeltype, CASE WHEN "
         "constraints.constraint_type = 'FOREIGN KEY' THEN 's' ELSE NULL END AS confmatchtype, "
         "true AS conislocal, 0::SMALLINT AS coninhcount, "
         "false AS connoinherit, CAST(list_transform(constraints.constraint_column_indexes, "
         "lambda column_index: CAST(column_index + 1 AS SMALLINT)) AS SMALLINT[]) AS conkey, " +
         confkey +
         " AS confkey, NULL::BIGINT[] AS conpfeqop, NULL::BIGINT[] AS conppeqop, "
         "NULL::BIGINT[] AS conffeqop, NULL::SMALLINT[] AS confdelsetcols, "
         "NULL::BIGINT[] AS conexclop, CASE WHEN constraints.constraint_type = 'CHECK' THEN "
         "constraints.constraint_text ELSE NULL END AS conbin FROM duckdb_constraints() AS "
         "constraints LEFT JOIN duckdb_tables() AS referenced_tables ON "
         "referenced_tables.database_name = constraints.database_name AND "
         "referenced_tables.schema_name = constraints.schema_name AND "
         "referenced_tables.table_name = constraints.referenced_table LEFT JOIN (SELECT "
         "database_name, schema_name, table_name, "
         "list(column_name ORDER BY column_index) AS column_names FROM duckdb_columns() WHERE "
         "database_name = current_database() GROUP BY database_name, schema_name, table_name) AS "
         "parent_columns ON parent_columns.database_name = constraints.database_name AND "
         "parent_columns.schema_name = constraints.schema_name AND parent_columns.table_name = "
         "constraints.referenced_table WHERE constraints.database_name = current_database() AND "
         "constraints.constraint_type IN ('PRIMARY KEY', 'UNIQUE', 'CHECK', 'FOREIGN KEY')";
}

std::string PgAttrdefSelect() {
  const std::string adrelid =
      "coalesce(__hyleon_table_oid(columns.database_name, columns.schema_name, "
      "columns.table_name), columns.table_oid)";
  return "SELECT row_number() OVER (ORDER BY columns.database_name, columns.schema_name, "
         "columns.table_name, columns.column_index)::BIGINT AS oid, " +
         adrelid +
         " AS adrelid, columns.column_index AS adnum, columns.column_default AS adbin "
         "FROM duckdb_columns() AS columns WHERE columns.database_name = "
         "current_database() AND columns.column_default IS NOT NULL";
}

std::string PgDescriptionSelect() {
  return "SELECT objoid, classoid, objsubid, description FROM ("
         "SELECT coalesce(__hyleon_table_oid(tables.database_name, tables.schema_name, "
         "tables.table_name), tables.table_oid) AS objoid, 1259::BIGINT AS classoid, "
         "0::INTEGER AS objsubid, tables.comment AS description FROM duckdb_tables() AS tables "
         "WHERE tables.database_name = current_database() AND NOT "
         "tables.internal AND tables.comment IS NOT NULL UNION ALL SELECT coalesce("
         "__hyleon_table_oid(columns.database_name, columns.schema_name, columns.table_name), "
         "columns.table_oid), 1259::BIGINT, columns.column_index, columns.comment FROM "
         "duckdb_columns() AS columns WHERE columns.database_name = current_database() AND NOT "
         "columns.internal AND columns.comment IS NOT NULL UNION ALL SELECT view_oid, "
         "1259::BIGINT, 0, comment FROM duckdb_views() WHERE database_name = "
         "current_database() AND NOT internal AND comment IS NOT NULL UNION ALL SELECT "
         "sequence_oid, 1259::BIGINT, 0, comment FROM duckdb_sequences() WHERE database_name = "
         "current_database() AND comment IS NOT NULL UNION ALL SELECT index_oid, 1259::BIGINT, "
         "0, comment FROM duckdb_indexes() WHERE comment IS NOT NULL UNION ALL SELECT CASE "
         "WHEN types.type_oid IS NULL THEN NULL WHEN types.logical_type = 'ENUM' AND "
         "types.type_name <> 'enum' THEN types.type_oid ELSE map_to_pg_oid(types.type_name) END, "
         "1247::BIGINT, 0, types.comment FROM duckdb_types() AS types WHERE types.type_oid IS NOT "
         "NULL AND NOT types.internal AND types.comment IS NOT NULL UNION ALL SELECT "
         "function_oid, 1255::BIGINT, 0, comment FROM duckdb_functions() WHERE NOT internal AND "
         "comment IS NOT NULL UNION ALL SELECT extensions.oid, 3079::BIGINT, 0, "
         "extensions.description FROM (SELECT row_number() OVER (ORDER BY extension_name)::BIGINT "
         "AS oid, description FROM duckdb_extensions() WHERE loaded) AS extensions WHERE "
         "extensions.description IS NOT NULL AND extensions.description <> '') AS descriptions";
}

std::string PgEnumSelect() {
  return "SELECT row_number() OVER (ORDER BY type_oid, list_position(labels, label))::BIGINT "
         "AS oid, type_oid AS enumtypid, CAST(list_position(labels, label) AS REAL) AS "
         "enumsortorder, label AS enumlabel FROM (SELECT type_oid, labels, UNNEST(labels) AS "
         "label FROM duckdb_types() WHERE logical_type = 'ENUM' AND type_name <> 'enum') AS "
         "enums";
}

const char* const kPgSequenceSelect =
    "SELECT sequence_oid AS seqrelid, 20::BIGINT AS seqtypid, CAST(start_value AS BIGINT) "
    "AS seqstart, CAST(increment_by AS BIGINT) AS seqincrement, CAST(max_value AS BIGINT) "
    "AS seqmax, CAST(min_value AS BIGINT) AS seqmin, 1::BIGINT AS seqcache, cycle AS seqcycle "
    "FROM duckdb_sequences() WHERE database_name = current_database()";

const char* const kPgSequencesSelect =
    "SELECT schema_name AS schemaname, sequence_name AS sequencename, current_user AS "
    "sequenceowner, 'bigint'::VARCHAR AS data_type, CAST(start_value AS BIGINT) AS "
    "start_value, CAST(min_value AS BIGINT) AS min_value, CAST(max_value AS BIGINT) AS "
    "max_value, CAST(increment_by AS BIGINT) AS increment_by, cycle, 1::BIGINT AS cache_size, "
    "CAST(last_value AS BIGINT) AS last_value FROM duckdb_sequences() WHERE database_name = "
    "current_database()";

const char* const kPgViewsSelect =
    "SELECT schema_name AS schemaname, view_name AS viewname, current_user AS viewowner, "
    "regexp_replace(sql, '^CREATE (OR REPLACE )?VIEW .*? AS ', '') AS definition FROM "
    "duckdb_views() WHERE database_name = current_database() AND (NOT internal OR "
    "database_name = 'system')";

const char* const kPgTablespaceSelect =
    "SELECT 0::BIGINT AS oid, 'pg_default'::VARCHAR AS spcname, 1::BIGINT AS spcowner, "
    "NULL::VARCHAR[] AS spcacl, NULL::VARCHAR[] AS spcoptions";

std::string ColDescriptionMacro() {
  return "(relation_oid, column_number) AS (SELECT columns.comment FROM (SELECT "
         "database_name, schema_name, table_name, table_oid, column_index, comment FROM "
         "duckdb_columns() WHERE database_name = current_database() AND comment IS NOT NULL) "
         "AS columns WHERE coalesce(__hyleon_table_oid(columns.database_name, "
         "columns.schema_name, columns.table_name), columns.table_oid) = relation_oid AND "
         "columns.column_index = column_number LIMIT 1)";
}

std::string ObjDescriptionMacro() {
  return "(object_oid, catalog_name) AS (CASE lower(CAST(catalog_name AS VARCHAR)) "
         "WHEN 'pg_class' THEN (SELECT description FROM ("
         "SELECT coalesce(__hyleon_table_oid(tables.database_name, tables.schema_name, "
         "tables.table_name), tables.table_oid) AS object_oid, tables.comment AS description "
         "FROM duckdb_tables() AS tables WHERE tables.database_name = current_database() AND NOT "
         "tables.internal AND tables.comment IS NOT NULL UNION ALL SELECT view_oid, comment "
         "FROM duckdb_views() WHERE database_name = current_database() AND NOT internal AND "
         "comment IS NOT NULL UNION ALL SELECT sequence_oid, comment FROM duckdb_sequences() "
         "WHERE database_name = current_database() AND comment IS NOT NULL UNION ALL SELECT "
         "index_oid, comment FROM duckdb_indexes() WHERE comment IS NOT NULL) AS objects WHERE "
         "objects.object_oid = object_oid AND objects.description IS NOT NULL LIMIT 1) WHEN "
         "'pg_type' THEN (SELECT types.comment FROM duckdb_types() AS types WHERE "
         "CASE WHEN types.type_oid IS NULL THEN NULL WHEN types.logical_type = 'ENUM' AND "
         "types.type_name <> 'enum' THEN types.type_oid ELSE map_to_pg_oid(types.type_name) END "
         "= object_oid AND NOT types.internal AND types.comment IS NOT NULL LIMIT 1) WHEN "
         "'pg_proc' THEN (SELECT functions.comment FROM duckdb_functions() AS functions WHERE "
         "functions.function_oid = object_oid AND NOT functions.internal AND "
         "functions.comment IS NOT NULL LIMIT 1) WHEN 'pg_extension' THEN (SELECT "
         "extensions.description FROM (SELECT row_number() OVER (ORDER BY extension_name)::BIGINT "
         "AS oid, description FROM duckdb_extensions() WHERE loaded) AS extensions WHERE "
         "extensions.oid = object_oid AND extensions.description IS NOT NULL AND "
         "extensions.description <> '' LIMIT 1) ELSE NULL::VARCHAR END)";
}

std::string PgAttributeRows(const std::string& inner) {
  return "SELECT attrelid, attname, atttypid, attlen, attnum, attcacheoff, atttypmod, attndims, " +
         PgTypeByValueExpression("atttypid", "false") + " AS attbyval, " +
         PgTypeAlignmentExpression("atttypid", "'i'") + " AS attalign, " +
         PgTypeStorageExpression("atttypid", "'x'") + " AS attstorage, " +
         "attcompression, attnotnull, atthasdef, atthasmissing, attidentity, attgenerated, "
         "attisdropped, attislocal, attinhcount, attstattarget, attcollation, attacl, attoptions, "
         "attfdwoptions, attmissingval FROM (" +
         inner + ") AS a";
}

std::string PgAttributeSelect() {
  const std::string attrelid =
      "coalesce(" + RegistryOidExpression("relations.join_id") + ", table_oid)";
  const std::string source = std::string("duckdb_columns() LEFT JOIN ") + kColumnRegistryJoin +
                             " relations ON relations.join_catalog = "
                             "duckdb_columns.database_name AND relations.join_schema = "
                             "duckdb_columns.schema_name AND relations.join_table = "
                             "duckdb_columns.table_name "
                             "WHERE duckdb_columns.database_name = current_database()";
  const std::string dimensions = "CASE WHEN " + ArrayTypeIdInList() + " THEN 1 ELSE 0 END";
  const std::string live_inner =
      "SELECT " + attrelid + " AS attrelid, column_name AS attname, " + PgTypeOidExpression() +
      " AS atttypid, 0 AS attstattarget, " + PgTypeLengthExpression() +
      " AS attlen, column_index AS attnum, " + dimensions + " AS attndims, -1 AS attcacheoff, " +
      PgTypeModifierExpression() +
      " AS atttypmod, NOT is_nullable AS attnotnull, column_default IS NOT NULL AS atthasdef, "
      "false AS atthasmissing, '' AS attidentity, '' AS attgenerated, false AS attisdropped, "
      "true AS attislocal, 0 AS attinhcount, 0 AS attcollation, NULL AS attcompression, "
      "NULL AS attacl, NULL AS attoptions, NULL AS attfdwoptions, NULL AS attmissingval FROM " +
      source;
  const std::string dropped_inner =
      "SELECT table_id AS attrelid, column_name AS attname, " + PgTypeOidExpression() +
      " AS atttypid, 0 AS attstattarget, " + PgTypeLengthExpression() +
      " AS attlen, column_index AS attnum, " + dimensions + " AS attndims, -1 AS attcacheoff, " +
      PgTypeModifierExpression() +
      " AS atttypmod, NOT not_null AS attnotnull, has_default AS atthasdef, "
      "false AS atthasmissing, '' AS attidentity, '' AS attgenerated, false AS attisdropped, "
      "true AS attislocal, 0 AS attinhcount, 0 AS attcollation, NULL AS attcompression, "
      "NULL AS attacl, NULL AS attoptions, NULL AS attfdwoptions, NULL AS attmissingval FROM "
      "pg_catalog.__hyleon_dropped_columns AS dropped WHERE dropped.catalog_name = "
      "current_database() AND EXISTS (SELECT 1 FROM pg_catalog.__hyleon_relation_registry AS "
      "live_tables WHERE live_tables.object_type = 'table' AND live_tables.state = 'live' "
      "AND live_tables.catalog_name = dropped.catalog_name "
      "AND live_tables.object_id = dropped.table_id)";
  return PgAttributeRows(live_inner) + " UNION ALL " + PgAttributeRows(dropped_inner);
}

std::string PgTypeSelect() {
  const std::string inner =
      "SELECT CASE WHEN type_oid IS NULL THEN NULL WHEN logical_type = "
      "'ENUM' AND type_name <> 'enum' THEN type_oid ELSE map_to_pg_oid(type_name) END AS oid, "
      "format_pg_type(logical_type, type_name) AS typname, schema_oid AS typnamespace, "
      "1 AS typowner, type_size AS engine_typlen, CASE WHEN logical_type='ENUM' THEN 'e' else "
      "'b' end AS typtype, CASE WHEN logical_type='ENUM' THEN 'E' WHEN "
      "type_category='NUMERIC' THEN 'N' WHEN "
      "type_category='STRING' THEN 'S' WHEN type_category='DATETIME' THEN 'D' WHEN "
      "type_category='BOOLEAN' THEN 'B' WHEN type_category='COMPOSITE' THEN 'C' WHEN "
      "type_category='USER' THEN 'U' ELSE 'X' END AS typcategory, false AS typispreferred, "
      "true AS typisdefined, ',' AS typdelim, 0::BIGINT AS typrelid, NULL AS typsubscript, "
      "0::BIGINT AS typelem, 0::BIGINT AS typarray, 0::BIGINT AS typinput, 0::BIGINT AS typoutput, "
      "0::BIGINT AS typreceive, 0::BIGINT AS typsend, 0::BIGINT AS typmodin, 0::BIGINT AS "
      "typmodout, 0::BIGINT AS typanalyze, false AS typnotnull, 0::BIGINT AS typbasetype, "
      "-1::INTEGER AS typtypmod, 0::INTEGER AS typndims, 0::BIGINT AS typcollation, "
      "NULL AS typdefaultbin, NULL AS typdefault, "
      "NULL AS typacl FROM duckdb_types() WHERE type_oid IS NOT NULL";
  return "SELECT oid, typname, typnamespace, typowner, " +
         PgTypeAttributeExpression(
             "oid",
             [](const PgTypeAttributes& attributes) { return std::to_string(attributes.length); },
             "engine_typlen") +
         " AS typlen, " + PgTypeByValueExpression("oid", "true") +
         " AS typbyval, typtype, "
         "typcategory, typispreferred, typisdefined, typdelim, typrelid, typsubscript, typelem, "
         "typarray, typinput, typoutput, typreceive, typsend, typmodin, typmodout, typanalyze, " +
         PgTypeAlignmentExpression("oid", "'i'") + " AS typalign, " +
         PgTypeStorageExpression("oid", "'p'") +
         " AS typstorage, typnotnull, typbasetype, typtypmod, typndims, typcollation, "
         "typdefaultbin, typdefault, typacl FROM (" +
         inner + ") AS t";
}

struct EngineViewEntry {
  const char* name;
  const char* select;
};

constexpr std::array<EngineViewEntry, 3> kEngineViews = {{
    {"pg_am",
     "SELECT 1::BIGINT oid, 'lance' amname, NULL::BIGINT amhandler, 't' amtype "
     "UNION ALL SELECT 2::BIGINT, 'art', NULL::BIGINT, 'i'"},

    {"pg_extension",
     "SELECT row_number() OVER (ORDER BY extension_name)::BIGINT AS oid, extension_name AS "
     "extname, 1::BIGINT AS extowner, 0::BIGINT AS extnamespace, false AS extrelocatable, "
     "extension_version AS extversion, NULL::BIGINT[] AS extconfig, "
     "NULL::VARCHAR[] AS extcondition FROM duckdb_extensions() WHERE loaded"},

    {"pg_tables",
     "SELECT tables.schema_name AS schemaname, tables.table_name AS tablename, current_user "
     "AS tableowner, NULL::VARCHAR AS tablespace, (tables.index_count > 0 OR "
     "__hyleon_table_has_index(tables.database_name, tables.schema_name, tables.table_name)) "
     "AS hasindexes, false AS hasrules, false AS hastriggers, false AS rowsecurity FROM "
     "duckdb_tables() AS tables WHERE tables.database_name = current_database() AND NOT "
     "tables.internal"},
}};

struct EmptyViewEntry {
  const char* name;
  const char* select;
};

constexpr std::array<EmptyViewEntry, 10> kEmptyViews = {{
    {"pg_policy",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS polname, NULL::BIGINT AS polrelid, "
     "NULL::VARCHAR AS polcmd, NULL::BOOLEAN AS polpermissive, NULL::BIGINT[] AS polroles, "
     "NULL::VARCHAR AS polqual, NULL::VARCHAR AS polwithcheck WHERE false"},

    {"pg_statistic_ext",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS stxrelid, NULL::VARCHAR AS stxname, "
     "NULL::BIGINT AS stxnamespace, NULL::BIGINT AS stxowner, "
     "NULL::INTEGER AS stxstattarget, NULL::SMALLINT[] AS stxkeys, "
     "NULL::VARCHAR[] AS stxkind, NULL::VARCHAR AS stxexprs WHERE false"},

    {"pg_inherits",
     "SELECT NULL::BIGINT AS inhrelid, NULL::BIGINT AS inhparent, "
     "NULL::INTEGER AS inhseqno, NULL::BOOLEAN AS inhdetachpending WHERE false"},

    {"pg_publication",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS pubname, NULL::BIGINT AS pubowner, "
     "NULL::BOOLEAN AS puballtables, NULL::BOOLEAN AS pubinsert, "
     "NULL::BOOLEAN AS pubupdate, NULL::BOOLEAN AS pubdelete, "
     "NULL::BOOLEAN AS pubtruncate, NULL::BOOLEAN AS pubviaroot WHERE false"},

    {"pg_publication_rel",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS prpubid, NULL::BIGINT AS prrelid, "
     "NULL::VARCHAR AS prqual, NULL::SMALLINT[] AS prattrs WHERE false"},

    {"pg_publication_namespace",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS pnpubid, "
     "NULL::BIGINT AS pnnspid WHERE false"},

    {"pg_collation",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS collname, "
     "NULL::BIGINT AS collnamespace, NULL::BIGINT AS collowner, "
     "NULL::VARCHAR AS collprovider, NULL::BOOLEAN AS collisdeterministic, "
     "NULL::INTEGER AS collencoding, NULL::VARCHAR AS collcollate, "
     "NULL::VARCHAR AS collctype, NULL::VARCHAR AS colliculocale, "
     "NULL::VARCHAR AS collicurules, NULL::VARCHAR AS collversion WHERE false"},

    {"pg_opclass",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS opcmethod, NULL::VARCHAR AS opcname, "
     "NULL::BIGINT AS opcnamespace, NULL::BIGINT AS opcowner, NULL::BIGINT AS opcfamily, "
     "NULL::BIGINT AS opcintype, NULL::BOOLEAN AS opcdefault, NULL::BIGINT AS opckeytype "
     "WHERE false"},

    {"pg_matviews",
     "SELECT NULL::VARCHAR AS schemaname, NULL::VARCHAR AS matviewname, NULL::VARCHAR AS "
     "matviewowner, NULL::VARCHAR AS tablespace, NULL::BOOLEAN AS hasindexes, "
     "NULL::BOOLEAN AS ispopulated, NULL::VARCHAR AS definition WHERE false"},

    {"pg_rewrite",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS rulename, NULL::BIGINT AS ev_class, "
     "NULL::VARCHAR AS ev_type, NULL::VARCHAR AS ev_enabled, NULL::BOOLEAN AS is_instead, "
     "NULL::VARCHAR AS ev_qual, NULL::VARCHAR AS ev_action WHERE false"},
}};

}

bool RequireDuckDbCatalog(duckdb::Connection& connection, std::string& error) {
  auto result = connection.Query(
      "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'duckdb_tables'");
  if (result == nullptr || result->HasError()) {
    error = "duckdb_functions: " + DescribeFailure(result.get()).message;
    return false;
  }
  return true;
}

void DropInternalView(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema,
                      const std::string& name) {
  auto* duck_schema = dynamic_cast<duckdb::DuckSchemaEntry*>(&schema);
  if (duck_schema == nullptr) {
    return;
  }
  CreateInternalView(transaction, schema, name, "SELECT 1");
  duck_schema->GetCatalogSet(duckdb::CatalogType::VIEW_ENTRY)
      .DropEntry(transaction, duckdb::Identifier(name), true, true);
}

duckdb::ScalarFunction RegclassScalarFunction() {
  static constexpr std::array<std::pair<std::string_view, uint32_t>, 29> kCatalogOids = {{
      {"pg_am", 2601},          {"pg_attrdef", 2604},    {"pg_attribute", 1249},
      {"pg_cast", 2605},        {"pg_class", 1259},      {"pg_collation", 3456},
      {"pg_constraint", 2606},  {"pg_database", 1262},   {"pg_depend", 2608},
      {"pg_description", 2609}, {"pg_enum", 3501},       {"pg_extension", 3079},
      {"pg_index", 2610},       {"pg_inherits", 2611},   {"pg_namespace", 2615},
      {"pg_opclass", 2616},     {"pg_operator", 2617},   {"pg_policy", 3256},
      {"pg_proc", 1255},        {"pg_rewrite", 2618},    {"pg_roles", 12000},
      {"pg_sequence", 2224},    {"pg_settings", 12104},  {"pg_statistic_ext", 3381},
      {"pg_tables", 12033},     {"pg_tablespace", 1213}, {"pg_trigger", 2620},
      {"pg_type", 1247},        {"pg_views", 12028},
  }};
  return duckdb::ScalarFunction(
      duckdb::Identifier("__hyleon_regclass"), {duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::BIGINT,
      [](duckdb::DataChunk& args, duckdb::ExpressionState&, duckdb::Vector& result) {
        for (duckdb::idx_t row = 0; row < args.size(); row++) {
          const auto value = args.GetValue(0, row);
          if (value.IsNull()) {
            result.SetValue(row, duckdb::Value());
            continue;
          }
          const std::string text = value.ToString();
          bool digits = !text.empty();
          for (const char character : text) {
            if (character < '0' || character > '9') {
              digits = false;
              break;
            }
          }
          if (digits) {
            result.SetValue(row, duckdb::Value::BIGINT(std::stoll(text)));
            continue;
          }
          std::string normalized = text;
          for (char& character : normalized) {
            if (character >= 'A' && character <= 'Z') {
              character = static_cast<char>(character - 'A' + 'a');
            }
          }
          constexpr std::string_view kPrefix = "pg_catalog.";
          if (normalized.starts_with(kPrefix)) {
            normalized.erase(0, kPrefix.size());
          }
          uint32_t oid = 0;
          for (const auto& [name, catalog_oid] : kCatalogOids) {
            if (name == normalized) {
              oid = catalog_oid;
              break;
            }
          }
          result.SetValue(row, oid == 0 ? duckdb::Value() : duckdb::Value::BIGINT(oid));
        }
      });
}

void AppendJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char character : text) {
    if (character == '"' || character == '\\') {
      out.push_back('\\');
    }
    out.push_back(character);
  }
  out.push_back('"');
}

duckdb::ScalarFunction JsonBuildObjectScalarFunction() {
  duckdb::vector<duckdb::LogicalType> const arguments = {
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BOOLEAN, duckdb::LogicalType::VARCHAR,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,  duckdb::LogicalType::VARCHAR,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BOOLEAN};
  return {duckdb::Identifier("json_build_object"), arguments, duckdb::LogicalType::JSON(),
          [](duckdb::DataChunk& args, duckdb::ExpressionState&, duckdb::Vector& result) {
            for (duckdb::idx_t row = 0; row < args.size(); row++) {
              std::string json = "{";
              for (duckdb::idx_t pair = 0; pair < 7; pair++) {
                if (pair > 0) {
                  json += ",";
                }
                const auto key = args.GetValue(2 * pair, row);
                if (!key.IsNull()) {
                  AppendJsonString(json, key.GetValue<std::string>());
                }
                json += ":";
                const auto value = args.GetValue(2 * pair + 1, row);
                if (value.IsNull()) {
                  json += "null";
                } else if (pair == 0 || pair == 6) {
                  json += value.GetValue<bool>() ? "true" : "false";
                } else {
                  json += std::to_string(value.GetValue<int64_t>());
                }
              }
              json += "}";
              result.SetValue(row, duckdb::Value(json).DefaultCastAs(duckdb::LogicalType::JSON()));
            }
          }};
}

bool InstallCatalogCompatibility(duckdb::Connection& connection, std::string_view user,
                                 std::string& error, std::string_view server_version) {
  const char* entry = "pg_catalog";
  return InstallPgCatalogEntries(
      connection, [&] { return std::string_view(entry); },
      "the compatibility view could not be created", error,
      [&](duckdb::CatalogTransaction transaction, duckdb::Catalog& catalog,
          duckdb::SchemaCatalogEntry& schema) {
        entry = "duckdb_functions";
        if (!RequireDuckDbCatalog(connection, error)) {
          return false;
        }
        entry = "__hyleon_numeric";
        CreateBareNumeric(transaction, schema);

        entry = "__hyleon_sum_numeric_quotient";
        duckdb::CreateScalarFunctionInfo quotient_info(IntegralSumQuotientFunction());
        hyleon::internal::RegisterHelperFunction(*transaction.db, quotient_info, entry);

        const std::string owner = user.empty() ? "hyleon" : std::string(user);

        entry = "version";
        const std::string version_prefix =
            "PostgreSQL " + std::string(server_version) + " (Hyleon ";
        CreatePgCatalogMacro(transaction, schema, "version",
                             "() AS " + duckdb::SQLString(version_prefix) +
                                 " || system.main.version() || " +
                                 duckdb::SQLString(std::string(")")));

        for (const auto& macro : kScalarMacros) {
          entry = macro.name;
          if (hyleon::internal::IsHelperName(macro.name)) {
            CreatePgCatalogParsedMacro(transaction, schema, macro.name, macro.definition);
          } else {
            CreatePgCatalogMacro(transaction, schema, macro.name, macro.definition);
          }
        }
        entry = "to_regtype";
        CreatePgCatalogMacro(
            transaction, schema, "to_regtype",
            "(type_name) AS (SELECT types.oid FROM pg_catalog.pg_type AS types WHERE "
            "types.typname = regexp_replace(type_name, '^.*\\.', '') LIMIT 1)");
        entry = "pg_get_serial_sequence";
        CreatePgCatalogMacro(transaction, schema, "pg_get_serial_sequence",
                             "(table_name, column_name) AS NULL::VARCHAR");
        entry = "json_build_object";
        duckdb::CreateScalarFunctionInfo json_info(JsonBuildObjectScalarFunction());
        PrepareInternalEntry(json_info, schema, entry);
        schema.CreateFunction(transaction, json_info);
        entry = "__hyleon_column_list";
        CreatePgCatalogMacro(
            transaction, schema, "__hyleon_column_list",
            "(relation_oid, column_numbers) AS (SELECT coalesce(string_agg(attributes.attname, "
            "', ' ORDER BY positions.ord), '') FROM unnest(range(1, "
            "array_length(column_numbers, 1) + 1)) AS positions(ord) JOIN "
            "pg_catalog.pg_attribute AS attributes ON "
            "attributes.attrelid = relation_oid AND attributes.attnum = "
            "column_numbers[positions.ord])");
        entry = "pg_get_constraintdef";
        CreatePgCatalogMacro(
            transaction, schema, "pg_get_constraintdef",
            "(constraint_oid, pretty := true) AS (SELECT CASE con.contype "
            "WHEN 'c' THEN CASE WHEN lower(coalesce(con.conbin, '')) LIKE 'check%' THEN con.conbin "
            "ELSE 'CHECK (' || coalesce(con.conbin, '') || ')' END "
            "WHEN 'p' THEN 'PRIMARY KEY (' || __hyleon_column_list(con.conrelid, con.conkey) || "
            "')' "
            "WHEN 'u' THEN 'UNIQUE (' || __hyleon_column_list(con.conrelid, con.conkey) || ')' "
            "WHEN 'f' THEN 'FOREIGN KEY (' || __hyleon_column_list(con.conrelid, con.conkey) || "
            "') REFERENCES ' || coalesce((SELECT ref_class.relname "
            "FROM pg_catalog.pg_class AS ref_class WHERE ref_class.oid = con.confrelid LIMIT 1), "
            "'') || '(' || __hyleon_column_list(con.confrelid, con.confkey) || ')' || "
            "CASE con.confupdtype WHEN 'c' THEN ' ON UPDATE CASCADE' "
            "WHEN 'r' THEN ' ON UPDATE RESTRICT' WHEN 'n' THEN ' ON UPDATE SET NULL' "
            "WHEN 'd' THEN ' ON UPDATE SET DEFAULT' ELSE '' END || "
            "CASE con.confdeltype WHEN 'c' THEN ' ON DELETE CASCADE' "
            "WHEN 'r' THEN ' ON DELETE RESTRICT' WHEN 'n' THEN ' ON DELETE SET NULL' "
            "WHEN 'd' THEN ' ON DELETE SET DEFAULT' ELSE '' END END FROM "
            "pg_catalog.pg_constraint AS con WHERE con.oid = constraint_oid LIMIT 1)");
        entry = "__hyleon_regclass";
        duckdb::CreateScalarFunctionInfo regclass_info(RegclassScalarFunction());
        hyleon::internal::RegisterHelperFunction(*transaction.db, regclass_info, entry);
        entry = "__hyleon_regtype";
        CreatePgCatalogMacro(
            transaction, schema, "__hyleon_regtype",
            "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
            "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN CAST(value AS BIGINT) "
            "ELSE (SELECT oid FROM pg_catalog.pg_type WHERE typname = "
            "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) END");
        entry = "__hyleon_regproc";
        CreatePgCatalogMacro(
            transaction, schema, "__hyleon_regproc",
            "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
            "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN CAST(value AS BIGINT) "
            "ELSE (SELECT oid FROM pg_catalog.pg_proc WHERE proname = "
            "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) END");
        entry = "__hyleon_regnamespace";
        CreatePgCatalogMacro(
            transaction, schema, "__hyleon_regnamespace",
            "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
            "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN CAST(value AS BIGINT) "
            "ELSE (SELECT oid FROM pg_catalog.pg_namespace WHERE nspname = "
            "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) END");
        entry = "format_type";
        CreatePgCatalogMacro(transaction, schema, "format_type", PgFormatTypeDefinition());
        entry = "quote_ident";
        CreatePgCatalogMacro(transaction, schema, "quote_ident", PgQuoteIdentDefinition());
        entry = "octet_length";
        CreatePgCatalogParsedMacro(transaction, schema, "octet_length",
                                   "(value VARCHAR) AS CAST(strlen(value) AS INTEGER)");
        for (const auto& macro : kTableMacros) {
          entry = macro.name;
          CreatePgCatalogParsedMacro(transaction, schema, macro.name, macro.definition);
        }
        for (const auto& macro : kJsonCompatibilityMacros) {
          entry = macro.name;
          CreatePgCatalogParsedMacro(transaction, schema, macro.name, macro.definition);
        }
        for (const auto& alias : kOidAliasTypes) {
          entry = alias.name;
          CreatePgCatalogType(transaction, schema, alias.name, duckdb::LogicalType(alias.type));
        }
        entry = "pg_catalog display";
        if (!InstallCatalogDisplay(connection, error)) {
          return false;
        }
        entry = "pg_get_userbyid";
        CreatePgCatalogMacro(
            transaction, schema, "pg_get_userbyid",
            "(role_oid) AS CASE WHEN role_oid = 0 THEN " + duckdb::SQLString(owner) +
                " ELSE (SELECT roles.name FROM pg_catalog.__hyleon_roles() AS roles "
                "WHERE roles.id = role_oid LIMIT 1) END");
        entry = "pg_class";
        CreateInternalView(transaction, schema, "pg_class", PgClassSelect());
        entry = "pg_attribute";
        CreateInternalView(transaction, schema, "pg_attribute", PgAttributeSelect());
        entry = "pg_index";
        if (!InstallCatalogDisplayIndexViews(connection, error)) {
          return false;
        }
        entry = "pg_type";
        CreateInternalView(transaction, schema, "pg_type", PgTypeSelect());
        for (const auto& view : kEngineViews) {
          entry = view.name;
          CreateInternalView(transaction, schema, view.name, view.select);
        }
        for (const auto& view : kEmptyViews) {
          entry = view.name;
          CreateInternalView(transaction, schema, view.name, view.select);
        }
        entry = "pg_attrdef";
        CreateInternalView(transaction, schema, "pg_attrdef", PgAttrdefSelect());
        entry = "pg_description";
        CreateInternalView(transaction, schema, "pg_description", PgDescriptionSelect());
        entry = "pg_enum";
        CreateInternalView(transaction, schema, "pg_enum", PgEnumSelect());
        entry = "pg_sequence";
        CreateInternalView(transaction, schema, "pg_sequence", kPgSequenceSelect);
        entry = "pg_sequences";
        CreateInternalView(transaction, schema, "pg_sequences", kPgSequencesSelect);
        entry = "pg_views";
        CreateInternalView(transaction, schema, "pg_views", kPgViewsSelect);
        entry = "pg_tablespace";
        CreateInternalView(transaction, schema, "pg_tablespace", kPgTablespaceSelect);
        entry = "col_description";
        CreatePgCatalogMacro(transaction, schema, "col_description", ColDescriptionMacro());
        entry = "obj_description";
        CreatePgCatalogMacro(transaction, schema, "obj_description", ObjDescriptionMacro());
        entry = "pg_constraint";
        CreateInternalView(transaction, schema, "pg_constraint", PgConstraintSelect());
        entry = "pg_settings";
        CreateInternalView(transaction, schema, "pg_settings", PgSettingsViewSelect());

        entry = "pg_roles";
        CreateInternalView(
            transaction, schema, "pg_roles",
            "SELECT r.id::BIGINT AS oid, r.name AS rolname, "
            "r.superuser AS rolsuper, true AS rolinherit, "
            "false AS rolcreaterole, false AS rolcreatedb, "
            "r.can_login AS rolcanlogin, false AS rolreplication, "
            "-1::INTEGER AS rolconnlimit, '********' AS rolpassword, "
            "NULL::TIMESTAMPTZ AS rolvaliduntil, false AS rolbypassrls, "
            "NULL::VARCHAR[] AS rolconfig FROM pg_catalog.__hyleon_roles() AS r "
            "UNION ALL SELECT 1::BIGINT AS oid, " +
                duckdb::SQLString(owner) +
                " AS rolname, false AS rolsuper, true AS rolinherit, "
                "false AS rolcreaterole, false AS rolcreatedb, true AS rolcanlogin, "
                "false AS rolreplication, -1::INTEGER AS rolconnlimit, '********' AS rolpassword, "
                "NULL::TIMESTAMPTZ AS rolvaliduntil, false AS rolbypassrls, "
                "NULL::VARCHAR[] AS rolconfig WHERE NOT EXISTS "
                "(SELECT 1 FROM pg_catalog.__hyleon_roles())");
        entry = "pg_group";
        CreateInternalView(transaction, schema, "pg_group",
                           "SELECT g.name AS groname, g.id::BIGINT AS grosysid, "
                           "COALESCE((SELECT list_sort(list(m.member_id)) "
                           "FROM pg_catalog.__hyleon_role_members() AS m WHERE m.role_id = g.id), "
                           "[]::BIGINT[]) AS grolist FROM pg_catalog.__hyleon_roles() AS g "
                           "WHERE NOT g.can_login");
        entry = "pg_auth_members";
        CreateInternalView(transaction, schema, "pg_auth_members",
                           "SELECT m.id::BIGINT AS oid, m.role_id::BIGINT AS roleid, "
                           "m.member_id::BIGINT AS member, m.grantor_id::BIGINT AS grantor, "
                           "false AS admin_option, true AS inherit_option, false AS set_option "
                           "FROM pg_catalog.__hyleon_role_members() AS m");
        entry = "pg_prepared_statements";
        DropInternalView(transaction, schema, "pg_prepared_statements");
        entry = "information_schema.columns";
        auto& information_schema =
            catalog.GetSchema(transaction, duckdb::Identifier("information_schema"));
        CreateInternalView(transaction, information_schema, "columns",
                           InformationSchemaColumnsSelect());
        entry = "information_schema.schemata";
        CreateInternalView(transaction, information_schema, "schemata",
                           "SELECT database_name AS catalog_name, schema_name, current_user AS "
                           "schema_owner, NULL::VARCHAR AS default_character_set_catalog, "
                           "NULL::VARCHAR AS default_character_set_schema, NULL::VARCHAR AS "
                           "default_character_set_name, NULL::VARCHAR AS sql_path FROM "
                           "duckdb_schemas()");
        entry = "information_schema._pg_expandarray";
        CreatePgCatalogParsedMacro(transaction, information_schema, "_pg_expandarray",
                                   "(arr) AS TABLE SELECT list_extract(arr, i) AS x, i AS n FROM "
                                   "range(1, array_length(arr, 1) + 1) AS r(i)");
        CreatePgCatalogParsedMacro(
            transaction, information_schema, "_pg_expandarray",
            "(arr) AS CASE WHEN arr IS NULL OR array_length(arr, 1) IS NULL OR "
            "array_length(arr, 1) = 0 THEN struct_pack(x := NULL, n := 0) "
            "ELSE struct_pack(x := list_extract(arr, 1), n := 1) END");
        entry = "information_schema compatibility views";
        for (const char* const name :
             {"character_sets", "check_constraints", "constraint_column_usage",
              "constraint_table_usage", "referential_constraints", "views"}) {
          DropInternalView(transaction, information_schema, name);
        }
        entry = "pg_catalog system views";
        InstallPgSystemViews(transaction, schema, information_schema);
        return true;
      });
}

}
