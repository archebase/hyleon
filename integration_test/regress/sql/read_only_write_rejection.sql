-- Every write entry point refuses to run on a read-only Lance catalog. Reads keep working; only
-- statements that would write the dataset, the registry or the catalog rows are refused.
--
-- Two read-only shapes are covered: an ATTACH ... LANCE_READ_ONLY namespace, and a registry
-- registration created with WITH (READ_ONLY = true) at a location another database owns.

COPY (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance')
TO '/tmp/hyleon-pg-regress/scratch/read_only_write_rejection/tmp/read_only_write_test.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/read_only_write_rejection/tmp' AS ro_write_read_only_write_rejection (TYPE LANCE, lance_read_only true);

-- Reads keep working.
SELECT count(*) FROM ro_write_read_only_write_rejection.public.read_only_write_test;

\set VERBOSITY sqlstate
OPTIMIZE TABLE ro_write_read_only_write_rejection.public.read_only_write_test;

VACUUM TABLE ro_write_read_only_write_rejection.public.read_only_write_test;

ALTER TABLE ro_write_read_only_write_rejection.public.read_only_write_test ADD COLUMN extra INTEGER;

TRUNCATE TABLE ro_write_read_only_write_rejection.public.read_only_write_test;

DELETE FROM ro_write_read_only_write_rejection.public.read_only_write_test;

INSERT INTO ro_write_read_only_write_rejection.public.read_only_write_test
SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance';

UPDATE ro_write_read_only_write_rejection.public.read_only_write_test SET age = age;

CREATE TABLE ro_write_read_only_write_rejection.public.read_only_write_ctas AS SELECT 1 AS v;

DROP TABLE ro_write_read_only_write_rejection.public.read_only_write_test;
\set VERBOSITY default

-- The dataset itself must be untouched after all of the above.
SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/read_only_write_rejection/tmp/read_only_write_test.lance';

DETACH ro_write_read_only_write_rejection;

-- A read-only registration of somebody else's location refuses the index statements as well.
CREATE DATABASE ro_owner LOCATION '/tmp/hyleon-pg-regress/scratch/read_only_write_rejection/owned';

CREATE TABLE ro_owner.public.t (age INTEGER);

INSERT INTO ro_owner.public.t VALUES (1), (2);

CREATE DATABASE ro_view LOCATION '/tmp/hyleon-pg-regress/scratch/read_only_write_rejection/owned' WITH (READ_ONLY = true);

SELECT count(*) FROM ro_view.public.t;

\set VERBOSITY sqlstate
CREATE INDEX ro_view_idx ON ro_view.public.t USING BTREE (age);

CREATE INDEX ro_view_idx WITH (mode = 'append');

DROP INDEX ro_view_idx;

OPTIMIZE TABLE ro_view.public.t;

VACUUM TABLE ro_view.public.t;
\set VERBOSITY default

-- The registration is a registration: DROP and PURGE end the rows and never touch the location.
DROP DATABASE ro_view;

PURGE DATABASE ro_view;

SELECT count(*) FROM ro_owner.public.t;

DROP DATABASE ro_owner;

PURGE DATABASE ro_owner;
