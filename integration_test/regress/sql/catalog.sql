-- The catalog a client reads back: what CREATE SCHEMA/TABLE/VIEW leaves behind, and the queries a
-- tool asks information_schema.
CREATE SCHEMA corpus_schema;
CREATE TABLE corpus_schema.first_table (id INTEGER, note VARCHAR);
CREATE VIEW corpus_schema.first_view AS SELECT id FROM corpus_schema.first_table;
SELECT table_schema, table_name, table_type
FROM information_schema.tables
WHERE table_schema = 'corpus_schema'
ORDER BY table_name;
SELECT column_name, is_nullable
FROM information_schema.columns
WHERE table_schema = 'corpus_schema' AND table_name = 'first_table'
ORDER BY ordinal_position;
SELECT count(*) AS schemas FROM information_schema.schemata WHERE schema_name = 'corpus_schema';
-- The type names a tool reads out of information_schema are PostgreSQL's, not the engine's.
SELECT column_name, data_type
FROM information_schema.columns
WHERE table_schema = 'corpus_schema' AND table_name = 'first_table'
ORDER BY ordinal_position;
CREATE VIEW corpus_schema.typed_view AS SELECT 'abc'::BLOB AS payload, 1::UBIGINT AS big, [1, 2] AS tags;
SELECT column_name, data_type
FROM information_schema.columns
WHERE table_schema = 'corpus_schema' AND table_name = 'typed_view'
ORDER BY ordinal_position;
-- The column type oid, length and modifier a tool reads out of pg_attribute are PostgreSQL's.
CREATE VIEW corpus_schema.attribute_view AS SELECT true AS flag, 1::INTEGER AS counter, 'note'::VARCHAR AS note, 1.5::DECIMAL(18, 3) AS amount;
SELECT attname, atttypid, attlen, atttypmod
FROM pg_catalog.pg_attribute
WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'attribute_view')
ORDER BY attnum;
DROP VIEW corpus_schema.attribute_view;
DROP VIEW corpus_schema.typed_view;
DROP VIEW corpus_schema.first_view;
DROP TABLE corpus_schema.first_table;
DROP SCHEMA corpus_schema;

PURGE SCHEMA corpus_schema;
