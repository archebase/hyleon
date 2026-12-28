#include "pgwire/catalog_compat.hpp"
#include "catalog_internal.hpp"
#include "json_compat.hpp"
#include "numeric_quotient.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/errors.hpp"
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

void CreateBareNumeric(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema) {
  duckdb::ScalarFunction function(duckdb::Identifier("__hyleon_numeric"),
                                  {duckdb::LogicalType::ANY}, duckdb::LogicalType::DECIMAL(18, 3),
                                  duckdb::ScalarFunction::NopFunction);
  function.SetResolveTypesCallback(ResolveBareNumeric);
  duckdb::CreateScalarFunctionInfo info(function);
  PrepareInternalEntry(info, schema, "__hyleon_numeric");
  schema.CreateFunction(transaction, info);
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
  auto parser = duckdb::Parser::GetBuiltinParser();
  parser.ParseQuery("CREATE MACRO __dummy__" + definition);
  if (parser.statements.size() != 1 ||
      parser.statements[0]->type != duckdb::StatementType::CREATE_STATEMENT) {
    throw std::runtime_error("could not parse the definition of " + name);
  }
  auto& statement = parser.statements[0]->Cast<duckdb::CreateStatement>();
  auto info = duckdb::unique_ptr_cast<duckdb::CreateInfo, duckdb::CreateMacroInfo>(
      std::move(statement.info));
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
  std::string names = "CASE type_oid";
  std::string array_suffixes = "CASE type_oid";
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
  names += " ELSE '' END";
  array_suffixes += " ELSE '' END";
  const std::string decoration = "CASE type_oid" + PgFormatTypeModifierCases() + " ELSE '' END";
  return "(type_oid, typemod) AS " + names + " || CASE WHEN typemod > 0 THEN " + decoration +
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
     "(view_oid, pretty := true) AS (SELECT sql FROM duckdb_views() AS v "
     "WHERE v.view_oid = view_oid LIMIT 1)"},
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
    "state AS join_state, purge_started_at AS join_purge_started_at "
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
         "0 reltype, 0 reloftype, 0 relowner, 1 relam, 0 relfilenode, 0 reltablespace, 0 relpages, "
         "CASE WHEN relations.join_id IS NULL THEN estimated_size::real ELSE "
         "CAST(__hyleon_relation_rows(" +
         table_oid +
         ", current_database()) AS DOUBLE) END reltuples, "
         "0 relallvisible, 0 reltoastrelid, "
         "(index_count > 0 OR EXISTS (SELECT 1 FROM pg_catalog.__hyleon_index_registry AS "
         "registry_indexes WHERE registry_indexes.table_oid = " +
         table_oid +
         ")) relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end relpersistence, 'r' "
         "relkind, column_count relnatts, check_constraint_count relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, NULL relreplident, "
         "false relispartition, 0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, " +
         reloptions +
         " reloptions, NULL relpartbound, "
         "coalesce(relations.join_state, 'live') state, "
         "relations.join_location location, __hyleon_relation_version(" +
         table_oid + ", current_database()) dataset_version, __hyleon_relation_fragments(" +
         table_oid + ", current_database()) fragments, __hyleon_relation_size_bytes(" + table_oid +
         ", current_database()) disk_bytes, relations.join_purge_started_at purge_started_at, "
         "__hyleon_relation_fragments_json(" +
         table_oid +
         ", current_database()) fragments_json "
         "FROM " +
         table_source +
         " UNION ALL SELECT view_oid oid, view_name relname, schema_oid relnamespace, 0 reltype, "
         "0 reloftype, 0 relowner, 0 relam, 0 relfilenode, 0 reltablespace, 0 relpages, "
         "0 reltuples, 0 relallvisible, 0 reltoastrelid, false relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end relpersistence, "
         "'v' relkind, column_count relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, NULL relreplident, false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL dataset_version, "
         "NULL fragments, NULL disk_bytes, NULL purge_started_at, NULL fragments_json "
         "FROM duckdb_views() WHERE database_name = current_database() "
         "UNION ALL SELECT sequence_oid oid, sequence_name relname, schema_oid relnamespace, "
         "0 reltype, 0 reloftype, 0 relowner, 0 relam, 0 relfilenode, 0 reltablespace, "
         "0 relpages, 0 reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, "
         "case when temporary then 't' else 'p' end relpersistence, 'S' relkind, "
         "0 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, NULL relreplident, "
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
         "0 reltype, 0 reloftype, 0 relowner, 0 relam, 0 relfilenode, 0 reltablespace, "
         "0 relpages, NULL reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, 'p' relpersistence, 'i' relkind, "
         "1 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, NULL relreplident, false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL dataset_version, "
         "NULL fragments, registry_indexes.size_bytes disk_bytes, NULL purge_started_at, "
         "NULL fragments_json "
         "FROM pg_catalog.__hyleon_index_registry AS registry_indexes "
         "WHERE registry_indexes.catalog_name = current_database()";
}

std::string PgConstraintSelect() {
  const std::string table_oid =
      "coalesce(" + RegistryOidExpression("relations.join_id") + ", constraints.table_oid)";
  return "SELECT row_number() OVER (ORDER BY constraints.database_name, "
         "constraints.schema_name, constraints.table_name, constraints.constraint_index)::BIGINT "
         "AS oid, constraints.constraint_name AS conname, constraints.schema_oid AS connamespace, "
         "CASE constraints.constraint_type WHEN 'PRIMARY KEY' THEN 'p' WHEN 'UNIQUE' THEN 'u' "
         "ELSE 'c' END AS contype, false AS condeferrable, false AS condeferred, "
         "true AS convalidated, " +
         table_oid +
         " AS conrelid, 0::BIGINT AS contypid, 0::BIGINT AS conindid, 0::BIGINT AS conparentid, "
         "0::BIGINT AS confrelid, NULL::VARCHAR AS confupdtype, NULL::VARCHAR AS confdeltype, "
         "NULL::VARCHAR AS confmatchtype, true AS conislocal, 0::SMALLINT AS coninhcount, "
         "false AS connoinherit, CAST(list_transform(constraints.constraint_column_indexes, "
         "lambda column_index: CAST(column_index + 1 AS SMALLINT)) AS SMALLINT[]) AS conkey, "
         "NULL::SMALLINT[] AS confkey, NULL::BIGINT[] AS conpfeqop, NULL::BIGINT[] AS conppeqop, "
         "NULL::BIGINT[] AS conffeqop, NULL::SMALLINT[] AS confdelsetcols, "
         "NULL::BIGINT[] AS conexclop, CASE WHEN constraints.constraint_type = 'CHECK' THEN "
         "constraints.constraint_text ELSE NULL END AS conbin FROM duckdb_constraints() AS "
         "constraints LEFT JOIN " +
         kTableRegistryJoin +
         " relations ON relations.join_catalog = constraints.database_name AND "
         "relations.join_schema = constraints.schema_name AND "
         "relations.join_table = constraints.table_name WHERE constraints.database_name = "
         "current_database() AND constraints.constraint_type IN ('PRIMARY KEY', 'UNIQUE', "
         "'CHECK')";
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
      "0 AS typowner, type_size AS engine_typlen, CASE WHEN logical_type='ENUM' THEN 'e' else "
      "'b' end AS typtype, CASE WHEN type_category='NUMERIC' THEN 'N' WHEN "
      "type_category='STRING' THEN 'S' WHEN type_category='DATETIME' THEN 'D' WHEN "
      "type_category='BOOLEAN' THEN 'B' WHEN type_category='COMPOSITE' THEN 'C' WHEN "
      "type_category='USER' THEN 'U' ELSE 'X' END AS typcategory, false AS typispreferred, "
      "true AS typisdefined, NULL AS typdelim, NULL AS typrelid, NULL AS typsubscript, "
      "NULL AS typelem, NULL AS typarray, NULL AS typinput, NULL AS typoutput, "
      "NULL AS typreceive, NULL AS typsend, NULL AS typmodin, NULL AS typmodout, "
      "NULL AS typanalyze, NULL AS typnotnull, NULL AS typbasetype, NULL AS typtypmod, "
      "NULL AS typndims, NULL AS typcollation, NULL AS typdefaultbin, NULL AS typdefault, "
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
     "SELECT row_number() OVER ()::BIGINT AS oid, extension_name AS extname, "
     "0::BIGINT AS extowner, 0::BIGINT AS extnamespace, false AS extrelocatable, "
     "extension_version AS extversion, NULL::BIGINT[] AS extconfig, "
     "NULL::VARCHAR[] AS extcondition FROM duckdb_extensions() WHERE loaded"},

    {"pg_tables",
     "SELECT schema_name AS schemaname, table_name AS tablename, 'duckdb' AS tableowner, "
     "NULL::VARCHAR AS tablespace, (index_count > 0) AS hasindexes, false AS hasrules, "
     "false AS hastriggers, false AS rowsecurity FROM duckdb_tables() "
     "WHERE database_name = current_database() AND NOT internal"},
}};

struct EmptyViewEntry {
  const char* name;
  const char* select;
};

constexpr std::array<EmptyViewEntry, 24> kEmptyViews = {{
    {"pg_auth_members",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS roleid, NULL::BIGINT AS member, "
     "NULL::BIGINT AS grantor, "
     "false AS admin_option, false AS inherit_option, false AS set_option WHERE false"},

    {"pg_policy",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS polname, NULL::BIGINT AS polrelid, "
     "NULL::VARCHAR AS polcmd, NULL::BOOLEAN AS polpermissive, NULL::BIGINT[] AS polroles, "
     "NULL::VARCHAR AS polqual, NULL::VARCHAR AS polwithcheck WHERE false"},

    {"pg_default_acl",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS defaclrole, "
     "NULL::BIGINT AS defaclnamespace, NULL::VARCHAR AS defaclobjtype, "
     "NULL::VARCHAR[] AS defaclacl WHERE false"},

    {"pg_operator",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS oprname, NULL::BIGINT AS oprnamespace, "
     "NULL::BIGINT AS oprowner, NULL::VARCHAR AS oprkind, NULL::BOOLEAN AS oprcanmerge, "
     "NULL::BOOLEAN AS oprcanhash, NULL::BIGINT AS oprleft, NULL::BIGINT AS oprright, "
     "NULL::BIGINT AS oprresult, NULL::BIGINT AS oprcom, NULL::BIGINT AS oprnegate, "
     "NULL::BIGINT AS oprcode, NULL::BIGINT AS oprrest, NULL::BIGINT AS oprjoin WHERE false"},

    {"pg_conversion",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS conname, NULL::BIGINT AS connamespace, "
     "NULL::BIGINT AS conowner, NULL::INTEGER AS conforencoding, "
     "NULL::INTEGER AS contoencoding, NULL::BIGINT AS conproc, "
     "NULL::BOOLEAN AS condefault WHERE false"},

    {"pg_cast",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS castsource, NULL::BIGINT AS casttarget, "
     "NULL::BIGINT AS castfunc, NULL::VARCHAR AS castcontext, "
     "NULL::VARCHAR AS castmethod WHERE false"},

    {"pg_language",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS lanname, NULL::BIGINT AS lanowner, "
     "NULL::BOOLEAN AS lanispl, NULL::BOOLEAN AS lanpltrusted, "
     "NULL::BIGINT AS lanplcallfoid, NULL::BIGINT AS laninline, "
     "NULL::BIGINT AS lanvalidator, NULL::VARCHAR[] AS lanacl WHERE false"},

    {"pg_ts_config",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS cfgname, NULL::BIGINT AS cfgnamespace, "
     "NULL::BIGINT AS cfgowner, NULL::BIGINT AS cfgparser WHERE false"},

    {"pg_ts_dict",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS dictname, "
     "NULL::BIGINT AS dictnamespace, NULL::BIGINT AS dictowner, "
     "NULL::BIGINT AS dicttemplate, NULL::VARCHAR AS dictinitoption WHERE false"},

    {"pg_ts_parser",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS prsname, "
     "NULL::BIGINT AS prsnamespace, NULL::BIGINT AS prsstart, NULL::BIGINT AS prstoken, "
     "NULL::BIGINT AS prsend, NULL::BIGINT AS prsheadline, "
     "NULL::BIGINT AS prslextype WHERE false"},

    {"pg_ts_template",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS tmplname, "
     "NULL::BIGINT AS tmplnamespace, NULL::BIGINT AS tmplinit, "
     "NULL::BIGINT AS tmpllexize WHERE false"},

    {"pg_statistic_ext",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS stxrelid, NULL::VARCHAR AS stxname, "
     "NULL::BIGINT AS stxnamespace, NULL::BIGINT AS stxowner, "
     "NULL::INTEGER AS stxstattarget, NULL::SMALLINT[] AS stxkeys, "
     "NULL::VARCHAR[] AS stxkind, NULL::VARCHAR AS stxexprs WHERE false"},

    {"pg_event_trigger",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS evtname, NULL::VARCHAR AS evtevent, "
     "NULL::BIGINT AS evtowner, NULL::BIGINT AS evtfoid, NULL::VARCHAR AS evtenabled, "
     "NULL::VARCHAR[] AS evttags WHERE false"},

    {"pg_inherits",
     "SELECT NULL::BIGINT AS inhrelid, NULL::BIGINT AS inhparent, "
     "NULL::INTEGER AS inhseqno, NULL::BOOLEAN AS inhdetachpending WHERE false"},

    {"pg_db_role_setting",
     "SELECT NULL::BIGINT AS setdatabase, NULL::BIGINT AS setrole, "
     "NULL::VARCHAR[] AS setconfig WHERE false"},

    {"pg_foreign_server",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS srvname, NULL::BIGINT AS srvowner, "
     "NULL::BIGINT AS srvfdw, NULL::VARCHAR AS srvtype, NULL::VARCHAR AS srvversion, "
     "NULL::VARCHAR[] AS srvacl, NULL::VARCHAR[] AS srvoptions WHERE false"},

    {"pg_foreign_data_wrapper",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS fdwname, NULL::BIGINT AS fdwowner, "
     "NULL::BIGINT AS fdwhandler, NULL::BIGINT AS fdwvalidator, "
     "NULL::VARCHAR[] AS fdwacl, NULL::VARCHAR[] AS fdwoptions WHERE false"},

    {"pg_user_mappings",
     "SELECT NULL::BIGINT AS umid, NULL::BIGINT AS srvid, NULL::VARCHAR AS srvname, "
     "NULL::BIGINT AS umuser, NULL::VARCHAR AS usename, "
     "NULL::VARCHAR[] AS umoptions WHERE false"},

    {"pg_foreign_table",
     "SELECT NULL::BIGINT AS ftrelid, NULL::BIGINT AS ftserver, "
     "NULL::VARCHAR[] AS ftoptions WHERE false"},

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

    {"pg_subscription",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS subdbid, NULL::VARCHAR AS subskiplsn, "
     "NULL::VARCHAR AS subname, NULL::BIGINT AS subowner, NULL::BOOLEAN AS subenabled, "
     "NULL::BOOLEAN AS subbinary, NULL::VARCHAR AS substream, "
     "NULL::VARCHAR AS subtwophasestate, NULL::BOOLEAN AS subdisableonerr, "
     "NULL::BOOLEAN AS subpasswordrequired, NULL::BOOLEAN AS subrunasowner, "
     "NULL::VARCHAR AS subconninfo, NULL::VARCHAR AS subslotname, "
     "NULL::VARCHAR AS subsynccommit, NULL::VARCHAR[] AS subpublications, "
     "NULL::VARCHAR AS suborigin WHERE false"},

    {"pg_collation",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS collname, "
     "NULL::BIGINT AS collnamespace, NULL::BIGINT AS collowner, "
     "NULL::VARCHAR AS collprovider, NULL::BOOLEAN AS collisdeterministic, "
     "NULL::INTEGER AS collencoding, NULL::VARCHAR AS collcollate, "
     "NULL::VARCHAR AS collctype, NULL::VARCHAR AS colliculocale, "
     "NULL::VARCHAR AS collicurules, NULL::VARCHAR AS collversion WHERE false"},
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

bool InstallCatalogCompatibility(duckdb::Connection& connection, std::string_view user,
                                 std::string& error) {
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
        PrepareInternalEntry(quotient_info, schema, entry);
        schema.CreateFunction(transaction, quotient_info);

        const std::string owner = user.empty() ? "hyleon" : std::string(user);

        entry = "pg_get_userbyid";
        CreatePgCatalogMacro(transaction, schema, "pg_get_userbyid",
                             "(oid) AS " + duckdb::SQLString(owner));

        for (const auto& macro : kScalarMacros) {
          entry = macro.name;
          CreatePgCatalogMacro(transaction, schema, macro.name, macro.definition);
        }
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
        entry = "pg_constraint";
        CreateInternalView(transaction, schema, "pg_constraint", PgConstraintSelect());
        entry = "pg_settings";
        CreateInternalView(transaction, schema, "pg_settings", PgSettingsViewSelect());

        entry = "pg_roles";
        CreateInternalView(transaction, schema, "pg_roles",
                           "SELECT " + duckdb::SQLString(owner) +
                               " AS rolname, false AS rolsuper, true AS rolinherit, "
                               "false AS rolcreaterole, false AS rolcreatedb, true AS rolcanlogin, "
                               "false AS rolreplication, -1 AS rolconnlimit, "
                               "NULL::VARCHAR AS rolpassword, NULL::TIMESTAMPTZ AS rolvaliduntil, "
                               "false AS rolbypassrls, NULL::VARCHAR[] AS rolconfig, "
                               "1::BIGINT AS oid");
        entry = "information_schema.columns";
        auto& information_schema =
            catalog.GetSchema(transaction, duckdb::Identifier("information_schema"));
        CreateInternalView(transaction, information_schema, "columns",
                           std::string(kInformationSchemaColumnsSelectPrefix) +
                               PgDataTypeExpression() + kInformationSchemaColumnsSelectSuffix);
        entry = "pg_catalog system views";
        InstallPgSystemViews(transaction, schema, information_schema);
        return true;
      });
}

}
