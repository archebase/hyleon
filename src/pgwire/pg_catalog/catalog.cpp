#include "../detail/json_compat.hpp"
#include "../detail/numeric_quotient.hpp"
#include "common/detail/internal_catalog.hpp"
#include "common/detail/internal_names.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/catalog_compat.hpp"
#include "hyleon/pgwire/catalog_display.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"
#include "hyleon/pgwire/pg_system_views.hpp"
#include "pgwire/detail/catalog_internal.hpp"

#include <duckdb/common/constants.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/types.hpp>
#include <string>
#include <string_view>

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

using namespace ::hyleon::common;
#include "../detail/catalog_compat_internal.hpp"

namespace hyleon::pgwire {

bool RequireDuckDbCatalog(duckdb::Connection& connection, std::string& error) {
  auto result = connection.Query(
      "SELECT count(*) FROM duckdb_functions() "
      "WHERE function_name = 'duckdb_tables'");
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
        ::hyleon::common::RegisterHelperFunction(*transaction.db, quotient_info, entry);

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
          if (::hyleon::common::IsHelperName(macro.name)) {
            CreatePgCatalogParsedMacro(transaction, schema, macro.name, macro.definition);
          } else {
            CreatePgCatalogMacro(transaction, schema, macro.name, macro.definition);
          }
        }
        entry = "to_regtype";
        CreatePgCatalogMacro(transaction, schema, "to_regtype",
                             "(type_name) AS (SELECT types.oid FROM pg_catalog.pg_type AS types "
                             "WHERE "
                             "types.typname = regexp_replace(type_name, '^.*\\.', '') LIMIT 1)");
        entry = "pg_get_serial_sequence";
        CreatePgCatalogMacro(transaction, schema, "pg_get_serial_sequence",
                             "(table_name, column_name) AS NULL::VARCHAR");
        entry = "json_build_object";
        duckdb::CreateScalarFunctionInfo json_info(JsonBuildObjectScalarFunction());
        PrepareInternalEntry(json_info, schema, entry);
        schema.CreateFunction(transaction, json_info);
        entry = "__hyleon_column_list";
        CreatePgCatalogMacro(transaction, schema, "__hyleon_column_list",
                             "(relation_oid, column_numbers) AS (SELECT "
                             "coalesce(string_agg(attributes.attname, "
                             "', ' ORDER BY positions.ord), '') FROM unnest(range(1, "
                             "array_length(column_numbers, 1) + 1)) AS positions(ord) JOIN "
                             "pg_catalog.pg_attribute AS attributes ON "
                             "attributes.attrelid = relation_oid AND attributes.attnum = "
                             "column_numbers[positions.ord])");
        entry = "pg_get_constraintdef";
        CreatePgCatalogMacro(transaction, schema, "pg_get_constraintdef",
                             "(constraint_oid, pretty := true) AS (SELECT CASE con.contype "
                             "WHEN 'c' THEN CASE WHEN lower(coalesce(con.conbin, '')) LIKE "
                             "'check%' THEN con.conbin "
                             "ELSE 'CHECK (' || coalesce(con.conbin, '') || ')' END "
                             "WHEN 'p' THEN 'PRIMARY KEY (' || "
                             "__hyleon_column_list(con.conrelid, con.conkey) || "
                             "')' "
                             "WHEN 'u' THEN 'UNIQUE (' || __hyleon_column_list(con.conrelid, "
                             "con.conkey) || ')' "
                             "WHEN 'f' THEN 'FOREIGN KEY (' || "
                             "__hyleon_column_list(con.conrelid, con.conkey) || "
                             "') REFERENCES ' || coalesce((SELECT ref_class.relname "
                             "FROM pg_catalog.pg_class AS ref_class WHERE ref_class.oid = "
                             "con.confrelid LIMIT 1), "
                             "'') || '(' || __hyleon_column_list(con.confrelid, con.confkey) || "
                             "')' || "
                             "CASE con.confupdtype WHEN 'c' THEN ' ON UPDATE CASCADE' "
                             "WHEN 'r' THEN ' ON UPDATE RESTRICT' WHEN 'n' THEN ' ON UPDATE SET "
                             "NULL' "
                             "WHEN 'd' THEN ' ON UPDATE SET DEFAULT' ELSE '' END || "
                             "CASE con.confdeltype WHEN 'c' THEN ' ON DELETE CASCADE' "
                             "WHEN 'r' THEN ' ON DELETE RESTRICT' WHEN 'n' THEN ' ON DELETE SET "
                             "NULL' "
                             "WHEN 'd' THEN ' ON DELETE SET DEFAULT' ELSE '' END END FROM "
                             "pg_catalog.pg_constraint AS con WHERE con.oid = constraint_oid "
                             "LIMIT 1)");
        entry = "__hyleon_regclass";
        duckdb::CreateScalarFunctionInfo regclass_info(RegclassScalarFunction());
        ::hyleon::common::RegisterHelperFunction(*transaction.db, regclass_info, entry);
        entry = "__hyleon_regtype";
        CreatePgCatalogMacro(transaction, schema, "__hyleon_regtype",
                             "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
                             "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN "
                             "CAST(value AS BIGINT) "
                             "ELSE (SELECT oid FROM pg_catalog.pg_type WHERE typname = "
                             "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) "
                             "END");
        entry = "__hyleon_regproc";
        CreatePgCatalogMacro(transaction, schema, "__hyleon_regproc",
                             "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
                             "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN "
                             "CAST(value AS BIGINT) "
                             "ELSE (SELECT oid FROM pg_catalog.pg_proc WHERE proname = "
                             "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) "
                             "END");
        entry = "__hyleon_regnamespace";
        CreatePgCatalogMacro(transaction, schema, "__hyleon_regnamespace",
                             "(value) AS CASE WHEN value IS NULL THEN NULL::BIGINT WHEN "
                             "regexp_full_match(CAST(value AS VARCHAR), '[0-9]+') THEN "
                             "CAST(value AS BIGINT) "
                             "ELSE (SELECT oid FROM pg_catalog.pg_namespace WHERE nspname = "
                             "regexp_replace(CAST(value AS VARCHAR), '^.*\\.', '') LIMIT 1) "
                             "END");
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
        CreatePgCatalogMacro(transaction, schema, "pg_get_userbyid",
                             "(role_oid) AS CASE WHEN role_oid = 0 THEN " +
                                 duckdb::SQLString(owner) +
                                 " ELSE (SELECT roles.name FROM "
                                 "pg_catalog.__hyleon_roles() AS roles "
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
        CreateInternalView(transaction, schema, "pg_roles",
                           "SELECT r.id::BIGINT AS oid, r.name AS rolname, "
                           "r.superuser AS rolsuper, true AS rolinherit, "
                           "false AS rolcreaterole, false AS rolcreatedb, "
                           "r.can_login AS rolcanlogin, false AS rolreplication, "
                           "-1::INTEGER AS rolconnlimit, '********' AS rolpassword, "
                           "NULL::TIMESTAMPTZ AS rolvaliduntil, false AS rolbypassrls, "
                           "NULL::VARCHAR[] AS rolconfig FROM pg_catalog.__hyleon_roles() AS "
                           "r "
                           "UNION ALL SELECT 1::BIGINT AS oid, " +
                               duckdb::SQLString(owner) +
                               " AS rolname, false AS rolsuper, true AS rolinherit, "
                               "false AS rolcreaterole, false AS rolcreatedb, true AS "
                               "rolcanlogin, "
                               "false AS rolreplication, -1::INTEGER AS rolconnlimit, "
                               "'********' AS rolpassword, "
                               "NULL::TIMESTAMPTZ AS rolvaliduntil, false AS rolbypassrls, "
                               "NULL::VARCHAR[] AS rolconfig WHERE NOT EXISTS "
                               "(SELECT 1 FROM pg_catalog.__hyleon_roles())");
        entry = "pg_group";
        CreateInternalView(transaction, schema, "pg_group",
                           "SELECT g.name AS groname, g.id::BIGINT AS grosysid, "
                           "COALESCE((SELECT list_sort(list(m.member_id)) "
                           "FROM pg_catalog.__hyleon_role_members() AS m WHERE m.role_id = "
                           "g.id), "
                           "[]::BIGINT[]) AS grolist FROM pg_catalog.__hyleon_roles() AS g "
                           "WHERE NOT g.can_login");
        entry = "pg_auth_members";
        CreateInternalView(transaction, schema, "pg_auth_members",
                           "SELECT m.id::BIGINT AS oid, m.role_id::BIGINT AS roleid, "
                           "m.member_id::BIGINT AS member, m.grantor_id::BIGINT AS grantor, "
                           "false AS admin_option, true AS inherit_option, false AS "
                           "set_option "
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
                           "SELECT database_name AS catalog_name, schema_name, current_user "
                           "AS "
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

}  // namespace hyleon::pgwire
