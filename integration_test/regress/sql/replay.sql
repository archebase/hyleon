-- The statements a PostgreSQL import (PeerDB's QRep and normalize steps) sends before it writes:
-- a staging table that copies the target's shape and goes when the transaction that made it ends,
-- an upsert on the target's key, and the settings it reads on connect. Each one is read in the
-- engine's own words rather than refused.
\echo staging table
CREATE TABLE replay_target (id INTEGER, note VARCHAR);
INSERT INTO replay_target VALUES (1, 'one'), (2, 'two');
BEGIN;
CREATE TEMP TABLE replay_staging (LIKE replay_target) ON COMMIT DROP;
INSERT INTO replay_staging VALUES (3, 'three');
SELECT * FROM replay_staging ORDER BY id;
COMMIT;
\echo the staging table goes with its transaction
\set VERBOSITY sqlstate
SELECT count(*) FROM replay_staging;
\set VERBOSITY default
\echo a staging table that is only emptied when the transaction ends
BEGIN;
CREATE TEMP TABLE replay_cleared (LIKE replay_target) ON COMMIT DELETE ROWS;
INSERT INTO replay_cleared VALUES (9, 'nine');
SELECT count(*) FROM replay_cleared;
COMMIT;
SELECT count(*) FROM replay_cleared;
DROP TABLE replay_cleared;
\echo upsert
INSERT INTO replay_target (id, note) VALUES (1, 'ONE'), (3, 'three')
  ON CONFLICT (id) DO UPDATE SET note = EXCLUDED.note;
SELECT * FROM replay_target ORDER BY id;
\echo an upsert that keeps the row it found
INSERT INTO replay_target (id, note) VALUES (2, 'ignored') ON CONFLICT (id) DO NOTHING;
SELECT * FROM replay_target ORDER BY id;
\echo an upsert whose update has a condition that holds
INSERT INTO replay_target (id, note) VALUES (3, 'changed')
  ON CONFLICT (id) DO UPDATE SET note = EXCLUDED.note
  WHERE EXCLUDED.note <> replay_target.note;
SELECT * FROM replay_target ORDER BY id;
\echo an upsert whose update has a condition that does not hold
INSERT INTO replay_target (id, note) VALUES (1, 'ignored')
  ON CONFLICT (id) DO UPDATE SET note = EXCLUDED.note
  WHERE EXCLUDED.note = replay_target.note;
SELECT * FROM replay_target ORDER BY id;
\echo the settings an import reads
SHOW server_version_num;
SHOW max_identifier_length;
SELECT current_setting('server_version_num');
\echo the server an import finds
SELECT version() LIKE 'PostgreSQL 16%';
DROP TABLE replay_target;
