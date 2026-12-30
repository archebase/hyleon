#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"
#include "hyleon/pgwire/types.hpp"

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
using namespace ::hyleon::common::text;
#include "../detail/catalog_compat_internal.hpp"

namespace hyleon::pgwire::detail {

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
  ::hyleon::common::detail::RegisterHelperFunction(*transaction.db, info, "__hyleon_numeric");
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
  const std::string qualified = ::hyleon::common::detail::QualifyHelperSql(definition);
  auto parser = duckdb::Parser::GetBuiltinParser();
  parser.ParseQuery("CREATE MACRO __dummy__" + qualified);
  if (parser.statements.size() != 1 ||
      parser.statements[0]->type != duckdb::StatementType::CREATE_STATEMENT) {
    throw std::runtime_error("could not parse the definition of " + name);
  }
  auto& statement = parser.statements[0]->Cast<duckdb::CreateStatement>();
  auto info = duckdb::unique_ptr_cast<duckdb::CreateInfo, duckdb::CreateMacroInfo>(
      std::move(statement.info));
  if (::hyleon::common::detail::IsHelperName(name)) {
    ::hyleon::common::detail::RegisterHelperFunction(*transaction.db, *info, name);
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

std::string PgTypeByValueExpression(std::string_view subject, const char* fallback) {
  return PgTypeAttributeExpression(
      subject,
      [](const PgTypeAttributes& attributes) {
        return std::string(::hyleon::common::text::BoolText(attributes.by_value));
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
  names += " WHEN " + std::to_string(pg_oid::kJsonb) + " THEN 'jsonb'";
  names += " WHEN " + std::to_string(ArrayOidFor(pg_oid::kJsonb)) + " THEN 'jsonb'";
  add_array_suffix(ArrayOidFor(pg_oid::kJsonb));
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

}
