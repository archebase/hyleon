-- What psql prints for the meta-commands a user runs first. The listing carries the column headers,
-- the row count and the access method this server reports, which is the only place psql shows it.
-- The listing is filtered to a schema of its own: the corpus runs several files against one server,
-- and an unfiltered \dt would also list what the other files created.
--
-- The vector table pins the type display: FLOAT[4] is shown as float4[] by \d, not as integer[].
CREATE SCHEMA meta_listing;

CREATE TABLE meta_listing.meta_listed (id INTEGER, note VARCHAR);

CREATE TABLE meta_listing.meta_vectors (id INTEGER, embedding FLOAT[4]);

CREATE VIEW meta_listing.meta_view AS SELECT id FROM meta_listing.meta_listed;

CREATE ROLE meta_reader;

GRANT USAGE ON SCHEMA meta_listing TO meta_reader;

GRANT SELECT ON TABLE meta_listing.meta_listed TO meta_reader;

\l

\du

\dn meta_listing

\dp meta_listing.*

SELECT datname, pg_database_size(datname) >= 0 AS has_size
FROM pg_database
WHERE datname IN ('hyleon', 'hyleon_ro', 'system')
ORDER BY datname;

\dt meta_listing.*

\dt+ meta_listing.*

\d meta_listing.meta_listed

\d meta_listing.meta_vectors

-- pg_regress runs psql with HIDE_TABLEAM, so psql never prints the access method; the catalog says
-- which one a table uses, and that is the contract a tool reads.
SELECT am.amname AS access_method
FROM pg_catalog.pg_class c JOIN pg_catalog.pg_am am ON am.oid = c.relam
WHERE c.relname = 'meta_listed';

DROP VIEW meta_listing.meta_view;

DROP TABLE meta_listing.meta_listed;

DROP TABLE meta_listing.meta_vectors;

DROP SCHEMA meta_listing;

PURGE SCHEMA meta_listing;

DROP ROLE meta_reader;
