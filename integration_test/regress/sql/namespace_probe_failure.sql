-- A namespace that does not answer leaves the catalog attached read only. Merged from
-- src/physical_ai/lance/test/sql/namespace_probe_failure.test; the name carries the suffix `nsp` so
-- it cannot collide with the catalogs the other files of the run register.

-- The attach does not fail: the catalog is served read only, and nothing is guessed about what the
-- service behind it can do. Port 9 is the discard port, and nothing listens on it here.
ATTACH 'nsp_probe' AS nsp_unreachable (TYPE LANCE, ENDPOINT 'http://127.0.0.1:9');

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'nsp_unreachable';

-- A write is refused with the reason, not with a privilege problem the client cannot act on.
\set VERBOSITY sqlstate
CREATE TABLE nsp_unreachable.public.t (id BIGINT);
\set VERBOSITY default

\set VERBOSITY sqlstate
DROP TABLE nsp_unreachable.public.anything;
\set VERBOSITY default

DETACH nsp_unreachable;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'nsp_unreachable';
