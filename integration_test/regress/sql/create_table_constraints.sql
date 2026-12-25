-- What a CREATE TABLE declaration leaves behind on a Lance table: NOT NULL is stored in the
-- dataset and checked on write, while a unique constraint is recorded in the catalog and not
-- checked at all, and the statement says so. The decision reads the parsed statement, so a
-- keyword that is not a constraint draws no warning. The declaration stays readable from
-- information_schema, and hyleon_strict_unique turns the recorded key into a rule for INSERT.

ATTACH '/tmp/hyleon-pg-regress/scratch/create_table_constraints/tmp' AS ns_create_table_constraints (TYPE LANCE);
SET search_path = ns_create_table_constraints.public;

-- A column declared NOT NULL refuses a NULL, and the catalog reports the declaration back.
CREATE TABLE declared_not_null (id BIGINT, label VARCHAR NOT NULL);
\d declared_not_null
-- The refusal names the column and carries the Lance crate's source location, which differs
-- between a local build and the CI image, so this one statement is pinned by SQLSTATE.
\set VERBOSITY sqlstate
INSERT INTO declared_not_null VALUES (1, NULL);
\set VERBOSITY default
INSERT INTO declared_not_null VALUES (2, 'kept');
SELECT * FROM declared_not_null ORDER BY id;

-- A table that declares no constraint accepts a NULL in the same column position.
CREATE TABLE declared_nullable (id BIGINT, label VARCHAR);
INSERT INTO declared_nullable VALUES (1, NULL);
SELECT count(*) FROM declared_nullable;

-- A primary key and a UNIQUE are recorded, warned about, and not checked.
CREATE TABLE declared_primary_key (id BIGINT PRIMARY KEY, label VARCHAR);
CREATE TABLE declared_unique (id BIGINT, label VARCHAR UNIQUE);
INSERT INTO declared_primary_key VALUES (1, 'a');
INSERT INTO declared_primary_key VALUES (1, 'b');
SELECT count(*) FROM declared_primary_key;

-- The declaration is readable from the catalog, so a tool can find the key it cannot rely on.
SELECT constraint_type, constraint_name
FROM information_schema.table_constraints
WHERE table_name = 'declared_primary_key' AND constraint_type = 'PRIMARY KEY';
SELECT constraint_name, column_name
FROM information_schema.key_column_usage
WHERE table_name = 'declared_primary_key';

-- Strict unique mode refuses an INSERT that does not say how a duplicate key is handled, and it
-- leaves a table without a declared key alone.
SET hyleon_strict_unique = true;
INSERT INTO declared_primary_key VALUES (2, 'c');
INSERT INTO declared_unique VALUES (1, 'c');
INSERT INTO declared_not_null VALUES (3, 'still accepted');
INSERT INTO declared_primary_key (id, label) VALUES (2, 'c')
  ON CONFLICT (id) DO UPDATE SET label = EXCLUDED.label;
INSERT INTO declared_primary_key (id, label) VALUES (2, 'd') ON CONFLICT (id) DO NOTHING;
SELECT * FROM declared_primary_key ORDER BY id, label;
-- With the mode off the append stays unchecked, which is what the catalog records.
SET hyleon_strict_unique = false;
INSERT INTO declared_primary_key VALUES (2, 'e');
SELECT count(*) FROM declared_primary_key WHERE id = 2;

-- A word that is not a constraint draws no warning.
CREATE TABLE named_unique (id BIGINT);
CREATE TABLE default_keywords (id BIGINT, s VARCHAR DEFAULT 'primary key');
CREATE VIEW constraint_view AS SELECT 1 AS primary;

DROP TABLE declared_not_null;
DROP TABLE declared_nullable;
DROP TABLE declared_primary_key;
DROP TABLE declared_unique;
DROP TABLE named_unique;
DROP TABLE default_keywords;
DROP VIEW constraint_view;
