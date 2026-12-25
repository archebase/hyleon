-- CREATE TABLE in attached LANCE directory namespace

COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/namespace_create_table/tmp/nsroot_create_table_125/attach_create_table_seed.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_create_table/tmp/nsroot_create_table_125' AS ns_namespace_create_table (TYPE LANCE);

CREATE OR REPLACE TABLE ns_namespace_create_table.public.attach_create_table_empty (id BIGINT, s VARCHAR);

SELECT count(*) FROM ns_namespace_create_table.public.attach_create_table_empty;

CREATE OR REPLACE TABLE ns_namespace_create_table.public.attach_create_table_with_version
  (id BIGINT, s VARCHAR)
  WITH (data_storage_version = '2.0');

SELECT count(*) FROM ns_namespace_create_table.public.attach_create_table_with_version;

CREATE OR REPLACE TABLE ns_namespace_create_table.public.attach_create_table_ctas AS
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

SELECT count(*) FROM ns_namespace_create_table.public.attach_create_table_ctas;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/namespace_create_table/tmp/nsroot_create_table_125/attach_create_table_ctas.lance';

CREATE OR REPLACE TABLE ns_namespace_create_table.public.attach_create_table_ctas AS
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s;

SELECT sum(id) FROM ns_namespace_create_table.public.attach_create_table_ctas;

CREATE OR REPLACE TABLE ns_namespace_create_table.public.attach_create_table_ctas_with_version
  WITH (data_storage_version = '2.1')
AS
  SELECT 5::BIGINT AS id, 'v'::VARCHAR AS s;

SELECT sum(id) FROM ns_namespace_create_table.public.attach_create_table_ctas_with_version;

-- The writer names the crate source file it failed in, which is a build machine path, so the
-- message text cannot be pinned; the SQLSTATE is what a client can depend on.
\set VERBOSITY sqlstate
CREATE TABLE ns_namespace_create_table.public.attach_create_table_bad_version (id BIGINT)
  WITH (data_storage_version = 'bad_version');
\set VERBOSITY default

CREATE TABLE IF NOT EXISTS ns_namespace_create_table.public.attach_create_table_ctas AS
  SELECT 100::BIGINT AS id, 'x'::VARCHAR AS s;

SELECT sum(id) FROM ns_namespace_create_table.public.attach_create_table_ctas;

DROP TABLE IF EXISTS ns_namespace_create_table.public.attach_create_table_after_show;

SHOW TABLES FROM ns_namespace_create_table.public;

CREATE TABLE ns_namespace_create_table.public.attach_create_table_after_show (id BIGINT);

INSERT INTO ns_namespace_create_table.public.attach_create_table_after_show VALUES (1), (2);

SELECT count(*) FROM ns_namespace_create_table.public.attach_create_table_after_show;

DETACH ns_namespace_create_table;
