-- Accuracy checks for retained PostgreSQL catalog views and psql metadata commands.
CREATE SCHEMA catalog_accuracy;

CREATE TYPE catalog_accuracy.mood AS ENUM ('sad', 'happy');

CREATE TABLE catalog_accuracy.listed (
  id INTEGER DEFAULT 7,
  code VARCHAR(20),
  body TEXT,
  note VARCHAR DEFAULT 'alpha',
  ts TIMESTAMP,
  tz TIMESTAMPTZ,
  amount NUMERIC(10, 2)
);
COMMENT ON TABLE catalog_accuracy.listed IS 'catalog accuracy table';
COMMENT ON COLUMN catalog_accuracy.listed.note IS 'catalog accuracy column';
CREATE VIEW catalog_accuracy.listed_view AS SELECT id, note FROM catalog_accuracy.listed;
COMMENT ON VIEW catalog_accuracy.listed_view IS 'catalog accuracy view';
CREATE SEQUENCE catalog_accuracy.seq START 5 INCREMENT 2 MINVALUE 1 MAXVALUE 100 CYCLE;

CREATE TABLE catalog_accuracy.parent (
  id BIGINT PRIMARY KEY,
  code VARCHAR UNIQUE,
  amount INTEGER CHECK (amount > 0)
);
COMMENT ON TABLE catalog_accuracy.parent IS 'catalog accuracy parent';
COMMENT ON COLUMN catalog_accuracy.parent.code IS 'catalog accuracy parent code';
CREATE TABLE catalog_accuracy.child (
  id BIGINT PRIMARY KEY,
  parent_id BIGINT REFERENCES catalog_accuracy.parent(id)
);

\d catalog_accuracy.listed
\d+ catalog_accuracy.listed
\d catalog_accuracy.seq
\dT catalog_accuracy.*

SELECT datname, datdba
FROM pg_catalog.pg_database
WHERE datname IN ('hyleon', 'hyleon_ro', 'system')
ORDER BY datname;

SELECT count(*) AS tablespace_owner_matches
FROM pg_catalog.pg_tablespace
WHERE spcname = 'pg_default' AND spcowner = 1;

SELECT count(*) AS extension_owner_matches
FROM pg_catalog.pg_extension
WHERE extname = 'physical_ai' AND extowner = 1;

SELECT count(*) AS attrdef_rows
FROM pg_catalog.pg_attrdef AS defaults
JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = defaults.adrelid AND attributes.attnum = defaults.adnum
WHERE classes.relname = 'listed' AND defaults.adnum IN (1, 4)
  AND (defaults.adnum = 1 AND pg_catalog.pg_get_expr(defaults.adbin, defaults.adrelid) LIKE '%7%'
       OR defaults.adnum = 4 AND pg_catalog.pg_get_expr(defaults.adbin, defaults.adrelid) LIKE '%alpha%');

SELECT count(*) - count(DISTINCT defaults.oid) AS duplicate_attrdef_oids,
       count(*) - count(defaults.oid) AS null_attrdef_oids
FROM pg_catalog.pg_attrdef AS defaults
JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid
WHERE classes.relname = 'listed';

SELECT count(*) AS description_rows
FROM pg_catalog.pg_description AS descriptions
JOIN pg_catalog.pg_class AS classes ON classes.oid = descriptions.objoid
WHERE classes.relname = 'listed' AND descriptions.classoid = 1259;

SELECT count(*) AS null_description_rows
FROM pg_catalog.pg_description
WHERE description IS NULL;

SELECT pg_catalog.col_description(classes.oid, attributes.attnum) AS column_comment,
       pg_catalog.obj_description(classes.oid, 'pg_class') AS table_comment
FROM pg_catalog.pg_class AS classes
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = classes.oid AND attributes.attname = 'note'
WHERE classes.relname = 'listed';

SELECT pg_catalog.col_description(classes.oid, attributes.attnum) IS NULL AS uncommented_is_null
FROM pg_catalog.pg_class AS classes
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = classes.oid AND attributes.attname = 'body'
WHERE classes.relname = 'listed';

SELECT pg_catalog.obj_description(classes.oid, 'pg_class') AS view_comment,
       pg_catalog.pg_get_viewdef(classes.oid) LIKE 'CREATE %' AS viewdef_has_create_prefix
FROM pg_catalog.pg_class AS classes
WHERE classes.relname = 'listed_view';

SELECT count(*) AS view_owner_matches
FROM pg_catalog.pg_views
WHERE schemaname = 'catalog_accuracy' AND viewname = 'listed_view'
  AND viewowner = current_user AND definition NOT LIKE 'CREATE %';

SELECT count(*) AS system_views_in_pg_views
FROM pg_catalog.pg_views
WHERE schemaname IN ('pg_catalog', 'information_schema');

SELECT count(*) AS class_owner_matches
FROM pg_catalog.pg_class
WHERE relname IN ('listed', 'listed_view', 'seq') AND relowner = 1;

SELECT count(*) AS table_owner_matches
FROM pg_catalog.pg_tables
WHERE schemaname = 'catalog_accuracy' AND tablename = 'listed'
  AND tableowner = current_user;

SELECT types.typname, enums.enumlabel, enums.enumsortorder,
       enums.oid IS NOT NULL AS has_oid
FROM pg_catalog.pg_enum AS enums
JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid
WHERE types.typname = 'mood'
ORDER BY enums.enumsortorder;

SELECT count(*) - count(DISTINCT enums.oid) AS duplicate_enum_oids,
       count(*) - count(enums.oid) AS null_enum_oids
FROM pg_catalog.pg_enum AS enums
JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid
WHERE types.typname = 'mood';

SELECT classes.relname, constraints.contype, constraints.conname,
       constraints.confrelid = parent.oid AS fk_parent,
       constraints.confkey, constraints.conkey
FROM pg_catalog.pg_constraint AS constraints
JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid
LEFT JOIN pg_catalog.pg_class AS parent ON parent.oid = constraints.confrelid
WHERE classes.relname IN ('parent', 'child')
ORDER BY classes.relname, constraints.contype;

SELECT count(*) - count(DISTINCT constraints.oid) AS duplicate_constraint_oids,
       count(*) - count(constraints.oid) AS null_constraint_oids,
       count(*) FILTER (WHERE constraints.conname IS NULL OR constraints.conname = '') AS unnamed_constraints
FROM pg_catalog.pg_constraint AS constraints
JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid
WHERE classes.relname IN ('parent', 'child');

SELECT typname, typcategory, typrelid, typowner, typcollation
FROM pg_catalog.pg_type
WHERE typname IN ('mood', 'int8')
ORDER BY typname;

SELECT count(*) AS null_typrelids
FROM pg_catalog.pg_type
WHERE typrelid IS NULL;

SELECT classes.relname, sequences.seqtypid, sequences.seqcache, sequences.seqstart,
       sequences.seqincrement, sequences.seqmin, sequences.seqmax, sequences.seqcycle
FROM pg_catalog.pg_sequence AS sequences
JOIN pg_catalog.pg_class AS classes ON classes.oid = sequences.seqrelid
WHERE classes.relname = 'seq';

SELECT sequencename, sequenceowner, data_type, cache_size, start_value, min_value,
       max_value, increment_by, cycle
FROM pg_catalog.pg_sequences
WHERE schemaname = 'catalog_accuracy' AND sequencename = 'seq';

SELECT table_catalog = current_database() AS catalog_matches, table_type, table_comment
FROM information_schema.tables
WHERE table_schema = 'catalog_accuracy' AND table_name = 'listed';

SELECT count(*) > 0 AS has_system_tables
FROM information_schema.tables
WHERE table_catalog = 'system';

SELECT schema_owner FROM information_schema.schemata
WHERE catalog_name = current_database() AND schema_name = 'catalog_accuracy';

SELECT count(*) > 0 AS has_system_schemas
FROM information_schema.schemata
WHERE catalog_name = 'system';

SELECT count(*) AS schemata_outside_current_owner
FROM information_schema.schemata
WHERE schema_owner IS DISTINCT FROM current_user;

SELECT column_name, data_type, udt_schema, udt_name, numeric_precision, numeric_scale
FROM information_schema.columns
WHERE table_schema = 'catalog_accuracy' AND table_name = 'listed'
ORDER BY ordinal_position;

SELECT 'pg_class'::regclass::VARCHAR AS pg_class_oid;
SELECT 'pg_catalog.pg_class'::regclass::VARCHAR AS qualified_pg_class_oid;

SELECT count(*) AS function_owner_violations
FROM pg_catalog.pg_proc
WHERE proowner IS NULL OR proowner <> 1 OR prolang IS NULL OR prolang NOT IN (12, 14);

SELECT count(*) AS opclass_rows FROM pg_catalog.pg_opclass;
SELECT oid, opcmethod, opcname, opcnamespace, opcowner, opcfamily, opcintype,
       opcdefault, opckeytype
FROM pg_catalog.pg_opclass WHERE false;
SELECT count(*) AS matviews_rows FROM pg_catalog.pg_matviews;
SELECT schemaname, matviewname, matviewowner, tablespace, hasindexes, ispopulated, definition
FROM pg_catalog.pg_matviews WHERE false;
SELECT count(*) AS rewrite_rows FROM pg_catalog.pg_rewrite;
SELECT oid, rulename, ev_class, ev_type, ev_enabled, is_instead, ev_qual, ev_action
FROM pg_catalog.pg_rewrite WHERE false;
SELECT x, n FROM information_schema._pg_expandarray([10, 20]) ORDER BY n;

SELECT pg_catalog.version() = version() AS qualified_version_matches;

SHOW TRANSACTION ISOLATION LEVEL;

SELECT to_regtype('int4') > 0 AS regtype_found,
       to_regtype('__missing_type__') IS NULL AS regtype_missing;

SELECT pg_get_serial_sequence('catalog_accuracy.parent', 'id') IS NULL AS no_serial_sequence;

SELECT CAST('pg_catalog.pg_constraint' AS REGCLASS) AS catalog_constraint_oid;

SELECT json_build_object('always', true, 'start', 5, 'increment', 2, 'minvalue', 1,
                        'maxvalue', 100, 'cache', 1, 'cycle', true) AS identity_json;

SELECT (information_schema._pg_expandarray([10, 20])).x AS scalar_expand_x,
       (information_schema._pg_expandarray([10, 20])).n AS scalar_expand_n;

SELECT constraints.contype, constraints.conname,
       pg_get_constraintdef(constraints.oid) AS definition
FROM pg_catalog.pg_constraint AS constraints
JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid
WHERE classes.relname IN ('parent', 'child')
ORDER BY classes.relname, constraints.contype;

CREATE DATABASE catalog_accuracy_db LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_accuracy/db';
USE catalog_accuracy_db;
CREATE TABLE public.indexed AS SELECT 1::BIGINT AS id, 'a'::VARCHAR AS code;
CREATE INDEX catalog_accuracy_index ON public.indexed USING BTREE (code);
SELECT hasindexes FROM pg_catalog.pg_tables WHERE schemaname = 'public' AND tablename = 'indexed';
SELECT relname, relhasindex, relowner
FROM pg_catalog.pg_class
WHERE relname IN ('indexed', 'catalog_accuracy_index')
ORDER BY relname;
SELECT array_length(indexes.indkey, 1) AS key_count, indexes.indkey[1] AS key_column,
       attributes.attnum, indexes.indisunique, indexes.indisprimary
FROM pg_catalog.pg_index AS indexes
JOIN pg_catalog.pg_class AS index_class ON index_class.oid = indexes.indexrelid
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = indexes.indrelid AND attributes.attname = 'code'
WHERE index_class.relname = 'catalog_accuracy_index';
USE hyleon;
DROP DATABASE catalog_accuracy_db;
PURGE DATABASE catalog_accuracy_db;

DROP VIEW catalog_accuracy.listed_view;
DROP TABLE catalog_accuracy.child;
DROP TABLE catalog_accuracy.parent;
DROP TABLE catalog_accuracy.listed;
DROP SEQUENCE catalog_accuracy.seq;
DROP TYPE catalog_accuracy.mood;
DROP SCHEMA catalog_accuracy;

\c system
SELECT current_database(), current_schema();
SELECT count(*) > 0 AS has_system_class FROM pg_catalog.pg_class;
SELECT count(*) > 0 AS has_system_views FROM pg_catalog.pg_views;
SELECT count(*) > 0 AS has_system_columns
FROM information_schema.columns
WHERE table_catalog = current_database();
CREATE TABLE catalog_accuracy_write_probe (id INTEGER);
USE hyleon;
SELECT current_database(), current_schema();
USE system;
SELECT current_database(), current_schema();
USE system.information_schema;
SELECT current_database(), current_schema();
USE system.main;
SELECT current_database(), current_schema();
USE hyleon;
SELECT current_database(), current_schema();
