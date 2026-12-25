-- Schemas are directories below the catalog root and outlive a re-attach

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns' AS ns_namespace_schema (TYPE LANCE);

-- A table in the default schema stays a dataset directly below the root.
CREATE TABLE ns_namespace_schema.plain (id BIGINT);

INSERT INTO ns_namespace_schema.plain VALUES (1);

-- A schema is a directory below the root, its tables are datasets inside it.
CREATE SCHEMA ns_namespace_schema.analytics;

CREATE TABLE ns_namespace_schema.analytics.events (id BIGINT, ts TIMESTAMP);

INSERT INTO ns_namespace_schema.analytics.events VALUES (1, TIMESTAMP '2024-01-01 00:00:00');

SELECT count(*) FROM ns_namespace_schema.analytics.events;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/analytics/events.lance';

-- CREATE TABLE AS belongs to the schema it names: the dataset goes below that schema's directory
-- instead of below the root of the catalog.
CREATE TABLE ns_namespace_schema.analytics.events_as AS SELECT 1::BIGINT AS id UNION ALL SELECT 2::BIGINT;

SELECT count(*) FROM ns_namespace_schema.analytics.events_as;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/analytics/events_as.lance';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/events_as.lance/**');

-- The default schema keeps writing its datasets directly below the root.
CREATE TABLE ns_namespace_schema.plain_as AS SELECT 42::BIGINT AS id;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/plain_as.lance';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/analytics/plain_as.lance/**');

-- A name the default schema already holds must not decide a statement about the schema the
-- statement names. The collision branch used to read the root's dataset: CREATE TABLE AS reported
-- the name as taken although the target schema was empty, and CREATE OR REPLACE TABLE AS replaced
-- the default schema's data with the result of the schema's statement.
CREATE TABLE ns_namespace_schema.collide (id BIGINT);

INSERT INTO ns_namespace_schema.collide VALUES (100), (200), (300);

CREATE TEMP TABLE default_collide_snapshot AS
SELECT count(*) AS before_count FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/collide.lance/**');

CREATE TABLE ns_namespace_schema.analytics.collide AS SELECT 7::BIGINT AS id;

SELECT (SELECT count(*) FROM ns_namespace_schema.analytics.collide) AS in_schema,
       (SELECT count(*) FROM ns_namespace_schema.collide) AS in_default;

SELECT (SELECT id FROM ns_namespace_schema.analytics.collide) AS schema_value,
       (SELECT sum(id) FROM ns_namespace_schema.collide) AS default_sum;

CREATE OR REPLACE TABLE ns_namespace_schema.analytics.collide AS SELECT 9::BIGINT AS id;

SELECT (SELECT id FROM ns_namespace_schema.analytics.collide) AS schema_value,
       (SELECT sum(id) FROM ns_namespace_schema.collide) AS default_sum;

SELECT (before_count =
        (SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/collide.lance/**')))::INT
FROM default_collide_snapshot;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns/analytics/collide.lance/**');

SELECT count(*) FROM information_schema.schemata
WHERE catalog_name = 'ns_namespace_schema' AND schema_name = 'analytics';

-- Schemas and their tables are rediscovered when the catalog is attached again.
DETACH ns_namespace_schema;

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns' AS ns_namespace_schema (TYPE LANCE);

SELECT count(*) FROM ns_namespace_schema.analytics.events;

SELECT sum(id) FROM ns_namespace_schema.analytics.events_as;

SELECT (SELECT id FROM ns_namespace_schema.analytics.collide) AS schema_value,
       (SELECT sum(id) FROM ns_namespace_schema.collide) AS default_sum;

SELECT p.id + e.id FROM ns_namespace_schema.plain p JOIN ns_namespace_schema.analytics.events e ON true;

-- Dropping the table empties the directory, dropping the schema removes it.
DROP TABLE ns_namespace_schema.analytics.collide;

DROP TABLE ns_namespace_schema.analytics.events_as;

DROP TABLE ns_namespace_schema.analytics.events;

DROP SCHEMA ns_namespace_schema.analytics;

DETACH ns_namespace_schema;

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns' AS ns_namespace_schema (TYPE LANCE);

SELECT count(*) FROM ns_namespace_schema.analytics.events;

-- A schema name that could escape the catalog root is rejected.
CREATE SCHEMA ns_namespace_schema."bad/name";

-- A read only catalog rejects every write path.
ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_schema/schema_ns' AS ro_namespace_schema (TYPE LANCE, LANCE_READ_ONLY true);

SELECT count(*) FROM ro_namespace_schema.plain;

CREATE TABLE ro_namespace_schema.blocked (id BIGINT);

CREATE SCHEMA ro_namespace_schema.blocked_schema;

INSERT INTO ro_namespace_schema.plain VALUES (2);

DELETE FROM ro_namespace_schema.plain;

DROP TABLE ro_namespace_schema.plain;
