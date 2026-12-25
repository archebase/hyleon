-- ALTER TABLE schema evolution on a registry-backed table. The table is a Lance dataset like any
-- other, but its index lives in the registry, so the index operations below use the table target and
-- the index name only.
--
-- Two of the refusals end up in the Lance crate's source location and in the registry path of the
-- machine that built it, which differs between a local build and the CI image: those statements are
-- pinned by SQLSTATE (\set VERBOSITY sqlstate), everything else is compared as it is.

CREATE DATABASE evo_db LOCATION '/tmp/hyleon-pg-regress/scratch/dml_alter_table_schema_evolution/evo_db';

CREATE TABLE evo_db.public.evo (id BIGINT, age INTEGER, score DOUBLE);

INSERT INTO evo_db.public.evo VALUES (1, 10, 0.5), (2, 20, 1.5), (3, 30, 2.5);

SELECT count(*) FROM evo_db.public.evo;

COMMENT ON TABLE evo_db.public.evo IS 'table comment';

SELECT comment FROM duckdb_tables()
WHERE database_name = 'evo_db' AND schema_name = 'public' AND table_name = 'evo';

ALTER TABLE evo_db.public.evo ADD COLUMN age_plus_one BIGINT;

UPDATE evo_db.public.evo SET age_plus_one = age + 1;

SELECT sum(age_plus_one) FROM evo_db.public.evo;

ALTER TABLE evo_db.public.evo ADD COLUMN const_col INTEGER DEFAULT 42;

SELECT sum(const_col) FROM evo_db.public.evo;

COMMENT ON COLUMN evo_db.public.evo.age_plus_one IS 'col comment';

SELECT comment FROM duckdb_columns()
WHERE database_name = 'evo_db' AND schema_name = 'public' AND table_name = 'evo'
  AND column_name = 'age_plus_one';

CREATE INDEX age_idx ON evo_db.public.evo USING BTREE (age) \g /dev/null

SHOW INDEXES FROM evo_db.public.evo;

ALTER TABLE evo_db.public.evo RENAME COLUMN score TO score2;

SHOW INDEXES FROM evo_db.public.evo;

ALTER TABLE evo_db.public.evo ALTER COLUMN const_col SET NOT NULL;

SELECT column_name, is_nullable FROM duckdb_columns()
WHERE database_name = 'evo_db' AND schema_name = 'public' AND table_name = 'evo'
  AND column_name = 'const_col';

\set VERBOSITY sqlstate
INSERT INTO evo_db.public.evo(id, age, score2, age_plus_one, const_col) VALUES (4, 40, 42.5, 41, NULL);
\set VERBOSITY default

ALTER TABLE evo_db.public.evo ALTER COLUMN const_col DROP NOT NULL;

SELECT column_name, is_nullable FROM duckdb_columns()
WHERE database_name = 'evo_db' AND schema_name = 'public' AND table_name = 'evo'
  AND column_name = 'const_col';

-- Lance refuses to cast a column that still has an index attached, because the cast rewrites the
-- column data and would invalidate the index. Drop the index and repeat the cast.
\set VERBOSITY sqlstate
ALTER TABLE evo_db.public.evo ALTER COLUMN age TYPE BIGINT;
\set VERBOSITY default

DROP INDEX age_idx;

ALTER TABLE evo_db.public.evo ALTER COLUMN age TYPE BIGINT;

SHOW INDEXES FROM evo_db.public.evo;

SELECT sum(age) FROM evo_db.public.evo;

ALTER TABLE evo_db.public.evo DROP COLUMN score2;

\set VERBOSITY sqlstate
SELECT score2 FROM evo_db.public.evo LIMIT 1;
\set VERBOSITY default

DROP DATABASE evo_db;

PURGE DATABASE evo_db;
