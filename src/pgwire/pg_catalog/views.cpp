#include "pgwire/detail/catalog_internal.hpp"

#include <duckdb/common/constants.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/types.hpp>
#include <string>
#include <string_view>

#include "../detail/catalog_compat_internal.hpp"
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

constexpr const char* kTableRegistryJoin =
    "(SELECT catalog_name AS join_catalog, schema_name AS join_schema, "
    "object_name AS join_table, object_id AS join_id, location AS "
    "join_location, "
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
      "CASE WHEN relations.join_location IS NULL "
      "THEN NULL ELSE ['location=' || "
      "relations.join_location] END";
  return "SELECT " + table_oid +
         " oid, table_name relname, schema_oid relnamespace, "
         "0 reltype, 0 reloftype, coalesce(relations.join_owner_id, 1::BIGINT) "
         "relowner, 1 relam, "
         "0 relfilenode, 0 reltablespace, 0 relpages, "
         "CASE WHEN relations.join_id IS NULL THEN estimated_size::real ELSE "
         "CAST(__hyleon_relation_rows(" +
         table_oid +
         ", current_database()) AS DOUBLE) END reltuples, "
         "0 relallvisible, 0 reltoastrelid, "
         "(index_count > 0 OR __hyleon_relation_has_index(" +
         table_oid +
         ")) relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end "
         "relpersistence, 'r' "
         "relkind, column_count relnatts, check_constraint_count relchecks, "
         "false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'd' relreplident, "
         "false relispartition, 0 relrewrite, 0 relfrozenxid, NULL relminmxid, "
         "relations.join_acl "
         "relacl, " +
         reloptions +
         " reloptions, NULL relpartbound, "
         "coalesce(relations.join_state, 'live') state, "
         "relations.join_location location, CASE WHEN relations.join_id IS "
         "NULL THEN "
         "__hyleon_relation_version(" +
         table_oid +
         ", current_database()) ELSE relations.join_dataset_version END "
         "dataset_version, __hyleon_relation_fragments(" +
         table_oid + ", current_database()) fragments, __hyleon_relation_size_bytes(" + table_oid +
         ", current_database()) disk_bytes, relations.join_purge_started_at "
         "purge_started_at, "
         "__hyleon_relation_fragments_json(" +
         table_oid +
         ", current_database()) fragments_json "
         "FROM " +
         table_source +
         " UNION ALL SELECT view_oid oid, view_name relname, schema_oid "
         "relnamespace, 0 reltype, "
         "0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 reltablespace, 0 "
         "relpages, "
         "0 reltuples, 0 relallvisible, 0 reltoastrelid, false relhasindex, "
         "false relisshared, case when temporary then 't' else 'p' end "
         "relpersistence, "
         "'v' relkind, column_count relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, "
         "false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL "
         "reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL "
         "dataset_version, "
         "NULL fragments, NULL disk_bytes, NULL purge_started_at, NULL "
         "fragments_json "
         "FROM duckdb_views() WHERE database_name = current_database() "
         "UNION ALL SELECT sequence_oid oid, sequence_name relname, schema_oid "
         "relnamespace, "
         "0 reltype, 0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 "
         "reltablespace, "
         "0 relpages, 0 reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, "
         "case when temporary then 't' else 'p' end relpersistence, 'S' "
         "relkind, "
         "0 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, "
         "false relispartition, 0 relrewrite, 0 relfrozenxid, NULL relminmxid, "
         "NULL relacl, NULL reloptions, NULL relpartbound, 'live' state, NULL "
         "location, "
         "NULL dataset_version, NULL fragments, NULL disk_bytes, NULL "
         "purge_started_at, "
         "NULL fragments_json "
         "FROM duckdb_sequences() WHERE database_name = current_database() "
         "UNION ALL SELECT registry_indexes.indexrelid oid, "
         "registry_indexes.index_name relname, "
         "(SELECT tables.schema_oid FROM duckdb_tables() AS tables JOIN "
         "pg_catalog.__hyleon_relation_registry AS relations ON "
         "relations.object_type = 'table' "
         "AND relations.catalog_name = tables.database_name AND "
         "relations.schema_name = "
         "tables.schema_name AND relations.object_name = tables.table_name "
         "AND tables.database_name = current_database() WHERE "
         "relations.object_id = registry_indexes.table_id LIMIT 1) "
         "relnamespace, "
         "0 reltype, 0 reloftype, 1 relowner, 0 relam, 0 relfilenode, 0 "
         "reltablespace, "
         "0 relpages, NULL reltuples, 0 relallvisible, 0 reltoastrelid, "
         "false relhasindex, false relisshared, 'p' relpersistence, 'i' "
         "relkind, "
         "1 relnatts, 0 relchecks, false relhasrules, "
         "false relhastriggers, false relhassubclass, false relrowsecurity, "
         "false relforcerowsecurity, true relispopulated, 'n' relreplident, "
         "false relispartition, "
         "0 relrewrite, 0 relfrozenxid, NULL relminmxid, NULL relacl, NULL "
         "reloptions, "
         "NULL relpartbound, 'live' state, NULL location, NULL "
         "dataset_version, "
         "NULL fragments, registry_indexes.size_bytes disk_bytes, NULL "
         "purge_started_at, "
         "NULL fragments_json "
         "FROM pg_catalog.__hyleon_index_registry AS registry_indexes "
         "WHERE registry_indexes.catalog_name = current_database()";
}

std::string PgConstraintSelect() {
  const std::string table_oid =
      "coalesce(__hyleon_table_oid(constraints.database_name, "
      "constraints.schema_name, "
      "constraints.table_name), constraints.table_oid)";
  const std::string referenced_oid =
      "CASE WHEN constraints.constraint_type = 'FOREIGN KEY' THEN "
      "coalesce(__hyleon_table_oid(constraints.database_name, "
      "constraints.schema_name, "
      "constraints.referenced_table), referenced_tables.table_oid) ELSE 0 END";
  const std::string confkey =
      "CASE WHEN constraints.constraint_type = 'FOREIGN KEY' THEN "
      "CAST(list_transform("
      "constraints.referenced_column_names, lambda column_name: "
      "CAST(list_position("
      "parent_columns.column_names, column_name) AS SMALLINT)) AS SMALLINT[]) "
      "ELSE NULL::SMALLINT[] END";
  return "SELECT row_number() OVER (ORDER BY constraints.database_name, "
         "constraints.schema_name, constraints.table_name, "
         "constraints.constraint_index)::BIGINT "
         "AS oid, constraints.constraint_name AS conname, "
         "constraints.schema_oid AS connamespace, "
         "CASE constraints.constraint_type WHEN 'PRIMARY KEY' THEN 'p' WHEN "
         "'UNIQUE' THEN 'u' "
         "WHEN 'FOREIGN KEY' THEN 'f' ELSE 'c' END AS contype, false AS "
         "condeferrable, "
         "false AS condeferred, "
         "true AS convalidated, " +
         table_oid +
         " AS conrelid, 0::BIGINT AS contypid, 0::BIGINT AS conindid, "
         "0::BIGINT AS conparentid, " +
         referenced_oid +
         " AS confrelid, CASE WHEN constraints.constraint_type = 'FOREIGN KEY' "
         "THEN 'a' ELSE NULL END AS confupdtype, CASE WHEN "
         "constraints.constraint_type = "
         "'FOREIGN KEY' THEN 'a' ELSE NULL END AS confdeltype, CASE WHEN "
         "constraints.constraint_type = 'FOREIGN KEY' THEN 's' ELSE NULL END "
         "AS confmatchtype, "
         "true AS conislocal, 0::SMALLINT AS coninhcount, "
         "false AS connoinherit, "
         "CAST(list_transform(constraints.constraint_column_indexes, "
         "lambda column_index: CAST(column_index + 1 AS SMALLINT)) AS "
         "SMALLINT[]) AS conkey, " +
         confkey +
         " AS confkey, NULL::BIGINT[] AS conpfeqop, NULL::BIGINT[] AS "
         "conppeqop, "
         "NULL::BIGINT[] AS conffeqop, NULL::SMALLINT[] AS confdelsetcols, "
         "NULL::BIGINT[] AS conexclop, CASE WHEN constraints.constraint_type = "
         "'CHECK' THEN "
         "constraints.constraint_text ELSE NULL END AS conbin FROM "
         "duckdb_constraints() AS "
         "constraints LEFT JOIN duckdb_tables() AS referenced_tables ON "
         "referenced_tables.database_name = constraints.database_name AND "
         "referenced_tables.schema_name = constraints.schema_name AND "
         "referenced_tables.table_name = constraints.referenced_table LEFT "
         "JOIN (SELECT "
         "database_name, schema_name, table_name, "
         "list(column_name ORDER BY column_index) AS column_names FROM "
         "duckdb_columns() WHERE "
         "database_name = current_database() GROUP BY database_name, "
         "schema_name, table_name) AS "
         "parent_columns ON parent_columns.database_name = "
         "constraints.database_name AND "
         "parent_columns.schema_name = constraints.schema_name AND "
         "parent_columns.table_name = "
         "constraints.referenced_table WHERE constraints.database_name = "
         "current_database() AND "
         "constraints.constraint_type IN ('PRIMARY KEY', 'UNIQUE', 'CHECK', "
         "'FOREIGN KEY')";
}

std::string PgAttrdefSelect() {
  const std::string adrelid =
      "coalesce(__hyleon_table_oid(columns.database_name, columns.schema_name, "
      "columns.table_name), columns.table_oid)";
  return "SELECT row_number() OVER (ORDER BY columns.database_name, "
         "columns.schema_name, "
         "columns.table_name, columns.column_index)::BIGINT AS oid, " +
         adrelid +
         " AS adrelid, columns.column_index AS adnum, columns.column_default "
         "AS adbin "
         "FROM duckdb_columns() AS columns WHERE columns.database_name = "
         "current_database() AND columns.column_default IS NOT NULL";
}

std::string PgDescriptionSelect() {
  return "SELECT objoid, classoid, objsubid, description FROM ("
         "SELECT coalesce(__hyleon_table_oid(tables.database_name, "
         "tables.schema_name, "
         "tables.table_name), tables.table_oid) AS objoid, 1259::BIGINT AS "
         "classoid, "
         "0::INTEGER AS objsubid, tables.comment AS description FROM "
         "duckdb_tables() AS tables "
         "WHERE tables.database_name = current_database() AND NOT "
         "tables.internal AND tables.comment IS NOT NULL UNION ALL SELECT "
         "coalesce("
         "__hyleon_table_oid(columns.database_name, columns.schema_name, "
         "columns.table_name), "
         "columns.table_oid), 1259::BIGINT, columns.column_index, "
         "columns.comment FROM "
         "duckdb_columns() AS columns WHERE columns.database_name = "
         "current_database() AND NOT "
         "columns.internal AND columns.comment IS NOT NULL UNION ALL SELECT "
         "view_oid, "
         "1259::BIGINT, 0, comment FROM duckdb_views() WHERE database_name = "
         "current_database() AND NOT internal AND comment IS NOT NULL UNION "
         "ALL SELECT "
         "sequence_oid, 1259::BIGINT, 0, comment FROM duckdb_sequences() WHERE "
         "database_name = "
         "current_database() AND comment IS NOT NULL UNION ALL SELECT "
         "index_oid, 1259::BIGINT, "
         "0, comment FROM duckdb_indexes() WHERE comment IS NOT NULL UNION ALL "
         "SELECT CASE "
         "WHEN types.type_oid IS NULL THEN NULL WHEN types.logical_type = "
         "'ENUM' AND "
         "types.type_name <> 'enum' THEN types.type_oid ELSE "
         "map_to_pg_oid(types.type_name) END, "
         "1247::BIGINT, 0, types.comment FROM duckdb_types() AS types WHERE "
         "types.type_oid IS NOT "
         "NULL AND NOT types.internal AND types.comment IS NOT NULL UNION ALL "
         "SELECT "
         "function_oid, 1255::BIGINT, 0, comment FROM duckdb_functions() WHERE "
         "NOT internal AND "
         "comment IS NOT NULL UNION ALL SELECT extensions.oid, 3079::BIGINT, "
         "0, "
         "extensions.description FROM (SELECT row_number() OVER (ORDER BY "
         "extension_name)::BIGINT "
         "AS oid, description FROM duckdb_extensions() WHERE loaded) AS "
         "extensions WHERE "
         "extensions.description IS NOT NULL AND extensions.description <> '') "
         "AS descriptions";
}

std::string PgEnumSelect() {
  return "SELECT row_number() OVER (ORDER BY type_oid, list_position(labels, "
         "label))::BIGINT "
         "AS oid, type_oid AS enumtypid, CAST(list_position(labels, label) AS "
         "REAL) AS "
         "enumsortorder, label AS enumlabel FROM (SELECT type_oid, labels, "
         "UNNEST(labels) AS "
         "label FROM duckdb_types() WHERE logical_type = 'ENUM' AND type_name "
         "<> 'enum') AS "
         "enums";
}

std::string ColDescriptionMacro() {
  return "(relation_oid, column_number) AS (SELECT columns.comment FROM "
         "(SELECT "
         "database_name, schema_name, table_name, table_oid, column_index, "
         "comment FROM "
         "duckdb_columns() WHERE database_name = current_database() AND "
         "comment IS NOT NULL) "
         "AS columns WHERE coalesce(__hyleon_table_oid(columns.database_name, "
         "columns.schema_name, columns.table_name), columns.table_oid) = "
         "relation_oid AND "
         "columns.column_index = column_number LIMIT 1)";
}

std::string ObjDescriptionMacro() {
  return "(object_oid, catalog_name) AS (CASE lower(CAST(catalog_name AS "
         "VARCHAR)) "
         "WHEN 'pg_class' THEN (SELECT description FROM ("
         "SELECT coalesce(__hyleon_table_oid(tables.database_name, "
         "tables.schema_name, "
         "tables.table_name), tables.table_oid) AS object_oid, tables.comment "
         "AS description "
         "FROM duckdb_tables() AS tables WHERE tables.database_name = "
         "current_database() AND NOT "
         "tables.internal AND tables.comment IS NOT NULL UNION ALL SELECT "
         "view_oid, comment "
         "FROM duckdb_views() WHERE database_name = current_database() AND NOT "
         "internal AND "
         "comment IS NOT NULL UNION ALL SELECT sequence_oid, comment FROM "
         "duckdb_sequences() "
         "WHERE database_name = current_database() AND comment IS NOT NULL "
         "UNION ALL SELECT "
         "index_oid, comment FROM duckdb_indexes() WHERE comment IS NOT NULL) "
         "AS objects WHERE "
         "objects.object_oid = object_oid AND objects.description IS NOT NULL "
         "LIMIT 1) WHEN "
         "'pg_type' THEN (SELECT types.comment FROM duckdb_types() AS types "
         "WHERE "
         "CASE WHEN types.type_oid IS NULL THEN NULL WHEN types.logical_type = "
         "'ENUM' AND "
         "types.type_name <> 'enum' THEN types.type_oid ELSE "
         "map_to_pg_oid(types.type_name) END "
         "= object_oid AND NOT types.internal AND types.comment IS NOT NULL "
         "LIMIT 1) WHEN "
         "'pg_proc' THEN (SELECT functions.comment FROM duckdb_functions() AS "
         "functions WHERE "
         "functions.function_oid = object_oid AND NOT functions.internal AND "
         "functions.comment IS NOT NULL LIMIT 1) WHEN 'pg_extension' THEN "
         "(SELECT "
         "extensions.description FROM (SELECT row_number() OVER (ORDER BY "
         "extension_name)::BIGINT "
         "AS oid, description FROM duckdb_extensions() WHERE loaded) AS "
         "extensions WHERE "
         "extensions.oid = object_oid AND extensions.description IS NOT NULL "
         "AND "
         "extensions.description <> '' LIMIT 1) ELSE NULL::VARCHAR END)";
}

std::string PgAttributeRows(const std::string& inner) {
  return "SELECT attrelid, attname, atttypid, attlen, attnum, attcacheoff, "
         "atttypmod, attndims, " +
         PgTypeByValueExpression("atttypid", "false") + " AS attbyval, " +
         PgTypeAlignmentExpression("atttypid", "'i'") + " AS attalign, " +
         PgTypeStorageExpression("atttypid", "'x'") + " AS attstorage, " +
         "attcompression, attnotnull, atthasdef, atthasmissing, attidentity, "
         "attgenerated, "
         "attisdropped, attislocal, attinhcount, attstattarget, attcollation, "
         "attacl, attoptions, "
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
      " AS atttypmod, NOT is_nullable AS attnotnull, column_default IS NOT "
      "NULL AS atthasdef, "
      "false AS atthasmissing, '' AS attidentity, '' AS attgenerated, false AS "
      "attisdropped, "
      "true AS attislocal, 0 AS attinhcount, 0 AS attcollation, NULL AS "
      "attcompression, "
      "NULL AS attacl, NULL AS attoptions, NULL AS attfdwoptions, NULL AS "
      "attmissingval FROM " +
      source;
  const std::string dropped_inner =
      "SELECT table_id AS attrelid, column_name AS attname, " + PgTypeOidExpression() +
      " AS atttypid, 0 AS attstattarget, " + PgTypeLengthExpression() +
      " AS attlen, column_index AS attnum, " + dimensions + " AS attndims, -1 AS attcacheoff, " +
      PgTypeModifierExpression() +
      " AS atttypmod, NOT not_null AS attnotnull, has_default AS atthasdef, "
      "false AS atthasmissing, '' AS attidentity, '' AS attgenerated, false AS "
      "attisdropped, "
      "true AS attislocal, 0 AS attinhcount, 0 AS attcollation, NULL AS "
      "attcompression, "
      "NULL AS attacl, NULL AS attoptions, NULL AS attfdwoptions, NULL AS "
      "attmissingval FROM "
      "pg_catalog.__hyleon_dropped_columns AS dropped WHERE "
      "dropped.catalog_name = "
      "current_database() AND EXISTS (SELECT 1 FROM "
      "pg_catalog.__hyleon_relation_registry AS "
      "live_tables WHERE live_tables.object_type = 'table' AND "
      "live_tables.state = 'live' "
      "AND live_tables.catalog_name = dropped.catalog_name "
      "AND live_tables.object_id = dropped.table_id)";
  return PgAttributeRows(live_inner) + " UNION ALL " + PgAttributeRows(dropped_inner);
}

std::string PgTypeSelect() {
  const std::string inner =
      "SELECT CASE WHEN type_oid IS NULL THEN NULL WHEN logical_type = "
      "'ENUM' AND type_name <> 'enum' THEN type_oid ELSE "
      "map_to_pg_oid(type_name) END AS oid, "
      "format_pg_type(logical_type, type_name) AS typname, schema_oid AS "
      "typnamespace, "
      "1 AS typowner, type_size AS engine_typlen, CASE WHEN "
      "logical_type='ENUM' THEN 'e' else "
      "'b' end AS typtype, CASE WHEN logical_type='ENUM' THEN 'E' WHEN "
      "type_category='NUMERIC' THEN 'N' WHEN "
      "type_category='STRING' THEN 'S' WHEN type_category='DATETIME' THEN 'D' "
      "WHEN "
      "type_category='BOOLEAN' THEN 'B' WHEN type_category='COMPOSITE' THEN "
      "'C' WHEN "
      "type_category='USER' THEN 'U' ELSE 'X' END AS typcategory, false AS "
      "typispreferred, "
      "true AS typisdefined, ',' AS typdelim, 0::BIGINT AS typrelid, NULL AS "
      "typsubscript, "
      "0::BIGINT AS typelem, 0::BIGINT AS typarray, 0::BIGINT AS typinput, "
      "0::BIGINT AS typoutput, "
      "0::BIGINT AS typreceive, 0::BIGINT AS typsend, 0::BIGINT AS typmodin, "
      "0::BIGINT AS "
      "typmodout, 0::BIGINT AS typanalyze, false AS typnotnull, 0::BIGINT AS "
      "typbasetype, "
      "-1::INTEGER AS typtypmod, 0::INTEGER AS typndims, 0::BIGINT AS "
      "typcollation, "
      "NULL AS typdefaultbin, NULL AS typdefault, "
      "NULL AS typacl FROM duckdb_types() WHERE type_oid IS NOT NULL";
  return "SELECT oid, typname, typnamespace, typowner, " +
         PgTypeAttributeExpression(
             "oid",
             [](const PgTypeAttributes& attributes) { return std::to_string(attributes.length); },
             "engine_typlen") +
         " AS typlen, " + PgTypeByValueExpression("oid", "true") +
         " AS typbyval, typtype, "
         "typcategory, typispreferred, typisdefined, typdelim, typrelid, "
         "typsubscript, typelem, "
         "typarray, typinput, typoutput, typreceive, typsend, typmodin, "
         "typmodout, typanalyze, " +
         PgTypeAlignmentExpression("oid", "'i'") + " AS typalign, " +
         PgTypeStorageExpression("oid", "'p'") +
         " AS typstorage, typnotnull, typbasetype, typtypmod, typndims, "
         "typcollation, "
         "typdefaultbin, typdefault, typacl FROM (" +
         inner + ") AS t";
}

}  // namespace hyleon::pgwire
