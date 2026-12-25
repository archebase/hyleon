-- SHOW is a shortcut over pg_catalog: SHOW DATABASES and SHOW CATALOGS name the same rows,
-- SHOW SCHEMAS/TABLES/INDEXES list live objects, INCLUDE DROPPED adds the tombstones, and SHOW
-- CREATE TABLE returns the deterministic script of a table.
--
-- This file runs before any other file creates a database, so the instance-wide listings are the
-- deployment's own catalogs plus the one created below.

SHOW DATABASES;

SELECT datname, state FROM pg_catalog.pg_database
WHERE datname IN ('memory', 'system', 'temp') ORDER BY datname;

SHOW SCHEMAS FROM system;

SHOW TABLES FROM system.pg_catalog;

SHOW CATALOGS;

SHOW SCHEMAS FROM hyleon;

SHOW TABLES FROM hyleon.public;

CREATE DATABASE shw_db LOCATION '/tmp/hyleon-pg-regress/scratch/show_statements/shw_db';

CREATE TABLE shw_db.public.events (
  id BIGINT NOT NULL,
  note VARCHAR DEFAULT 'x'
);

COMMENT ON TABLE shw_db.public.events IS 'shown table';

CREATE INDEX events_idx ON shw_db.public.events USING BTREE (id) \g /dev/null

CREATE INDEX events_note_idx ON shw_db.public.events USING BTREE (note) \g /dev/null

SHOW DATABASES;

SHOW SCHEMAS FROM shw_db;

SHOW TABLES FROM shw_db.public;

SHOW INDEXES FROM shw_db.public.events;

-- The script is deterministic: columns in attnum order, one CREATE INDEX statement per index in
-- index-name order, comments included.
SHOW CREATE TABLE shw_db.public.events;

-- A dropped table is hidden by default and listed with INCLUDE DROPPED.
DROP TABLE shw_db.public.events;

SHOW TABLES FROM shw_db.public;

SHOW TABLES FROM shw_db.public INCLUDE DROPPED;

RESTORE TABLE shw_db.public.events;

SHOW TABLES FROM shw_db.public;

DROP DATABASE shw_db;

PURGE DATABASE shw_db;

SHOW DATABASES;
