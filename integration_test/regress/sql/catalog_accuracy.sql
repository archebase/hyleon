-- Accuracy checks for retained PostgreSQL catalog views and psql metadata commands.
CREATE SCHEMA catalog_accuracy;

CREATE TYPE catalog_accuracy.mood AS ENUM ('sad', 'happy');

CREATE TABLE catalog_accuracy.listed (
  id INTEGER DEFAULT 7,
  code VARCHAR(20),
  note VARCHAR DEFAULT 'alpha',
  created_at TIMESTAMP
);
COMMENT ON TABLE catalog_accuracy.listed IS 'catalog accuracy table';
COMMENT ON COLUMN catalog_accuracy.listed.note IS 'catalog accuracy column';
CREATE VIEW catalog_accuracy.listed_view AS SELECT id, note FROM catalog_accuracy.listed;
COMMENT ON VIEW catalog_accuracy.listed_view IS 'catalog accuracy view';
CREATE SEQUENCE catalog_accuracy.seq START 5 INCREMENT 2 MINVALUE 1 MAXVALUE 100 CYCLE;

CREATE TABLE catalog_accuracy.parent (
  id BIGINT PRIMARY KEY,
  code VARCHAR UNIQUE
);
CREATE TABLE catalog_accuracy.child (
  id BIGINT PRIMARY KEY,
  parent_id BIGINT REFERENCES catalog_accuracy.parent(id)
);

\d catalog_accuracy.listed
\d+ catalog_accuracy.listed
\d catalog_accuracy.seq
\dT catalog_accuracy.*

SELECT count(*) AS attrdef_rows
FROM pg_catalog.pg_attrdef AS defaults
JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = defaults.adrelid AND attributes.attnum = defaults.adnum
WHERE classes.relname = 'listed' AND attributes.attname = 'id' AND defaults.adnum = 1
  AND pg_catalog.pg_get_expr(defaults.adbin, defaults.adrelid) LIKE '%7%';

SELECT count(*) AS description_rows
FROM pg_catalog.pg_description AS descriptions
JOIN pg_catalog.pg_class AS classes ON classes.oid = descriptions.objoid
WHERE classes.relname = 'listed' AND descriptions.classoid = 1259;

SELECT pg_catalog.col_description(classes.oid, attributes.attnum) AS column_comment,
       pg_catalog.obj_description(classes.oid, 'pg_class') AS table_comment
FROM pg_catalog.pg_class AS classes
JOIN pg_catalog.pg_attribute AS attributes
  ON attributes.attrelid = classes.oid AND attributes.attname = 'note'
WHERE classes.relname = 'listed';

SELECT constraints.contype, constraints.conname,
       constraints.confrelid = parent.oid AS fk_parent,
       constraints.confkey, constraints.conkey
FROM pg_catalog.pg_constraint AS constraints
JOIN pg_catalog.pg_class AS child ON child.oid = constraints.conrelid
JOIN pg_catalog.pg_class AS parent ON parent.oid = constraints.confrelid
WHERE child.relname = 'child' AND parent.relname = 'parent'
  AND constraints.contype = 'f';

SELECT typname, typcategory, typrelid, typowner, typcollation
FROM pg_catalog.pg_type
WHERE typname IN ('mood', 'int8')
ORDER BY typname;

SELECT classes.relname, sequences.seqtypid, sequences.seqcache, sequences.seqstart,
       sequences.seqincrement, sequences.seqmin, sequences.seqmax, sequences.seqcycle
FROM pg_catalog.pg_sequence AS sequences
JOIN pg_catalog.pg_class AS classes ON classes.oid = sequences.seqrelid
WHERE classes.relname = 'seq';

SELECT sequencename, sequenceowner, data_type, cache_size, start_value, min_value,
       max_value, increment_by, cycle
FROM pg_catalog.pg_sequences
WHERE schemaname = 'catalog_accuracy' AND sequencename = 'seq';

SELECT viewowner, definition
FROM pg_catalog.pg_views
WHERE schemaname = 'catalog_accuracy' AND viewname = 'listed_view';

SELECT table_catalog = current_database() AS catalog_matches, table_type, table_comment
FROM information_schema.tables
WHERE table_schema = 'catalog_accuracy' AND table_name = 'listed';

SELECT schema_owner FROM information_schema.schemata
WHERE catalog_name = current_database() AND schema_name = 'catalog_accuracy';

SELECT column_name, data_type, udt_schema, udt_name
FROM information_schema.columns
WHERE table_schema = 'catalog_accuracy' AND table_name = 'listed'
ORDER BY ordinal_position;

SELECT 'pg_class'::regclass::VARCHAR AS pg_class_oid;
SELECT 'pg_catalog.pg_class'::regclass::VARCHAR AS qualified_pg_class_oid;

SELECT count(*) AS opclass_rows FROM pg_catalog.pg_opclass;
SELECT count(*) AS matviews_rows FROM pg_catalog.pg_matviews;
SELECT count(*) AS rewrite_rows FROM pg_catalog.pg_rewrite;
SELECT x, n FROM information_schema._pg_expandarray([10, 20]) ORDER BY n;

DROP VIEW catalog_accuracy.listed_view;
DROP TABLE catalog_accuracy.child;
DROP TABLE catalog_accuracy.parent;
DROP TABLE catalog_accuracy.listed;
DROP SEQUENCE catalog_accuracy.seq;
DROP TYPE catalog_accuracy.mood;
DROP SCHEMA catalog_accuracy;
