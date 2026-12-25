-- The binary format of a file is read and written by this server, not by the query engine, which has
-- neither a reader nor a writer for it: the file goes through the same loader a client's COPY
-- streams into, so a value keeps the type the column declared across the round trip.

CREATE TABLE copy_file_binary_source (id INTEGER, c BIGINT[], u UUID, j JSON);

INSERT INTO copy_file_binary_source VALUES
  (1, ARRAY[NULL, 5]::BIGINT[], '11111111-2222-3333-4444-555555555555', '{"a":1}'),
  (2, ARRAY[NULL]::BIGINT[], '22222222-3333-4444-5555-666666666666', '{"b":[1,2]}');

COPY copy_file_binary_source
  TO '/tmp/hyleon-pg-regress/scratch/copy_file_binary/tmp/rows.bin' (FORMAT binary);

CREATE TABLE copy_file_binary_target (id INTEGER, c BIGINT[], u UUID, j JSON);

COPY copy_file_binary_target
  FROM '/tmp/hyleon-pg-regress/scratch/copy_file_binary/tmp/rows.bin' (FORMAT binary);

SELECT count(*) FROM copy_file_binary_target;

SELECT id, c::text, u::VARCHAR, j ->> 'a' FROM copy_file_binary_target ORDER BY id;

-- A query is exported the same way a table is.
COPY (SELECT 7::BIGINT AS n, 'x'::VARCHAR AS s)
  TO '/tmp/hyleon-pg-regress/scratch/copy_file_binary/tmp/query.bin' (FORMAT binary);

CREATE TABLE copy_file_binary_query (n BIGINT, s VARCHAR);

COPY copy_file_binary_query
  FROM '/tmp/hyleon-pg-regress/scratch/copy_file_binary/tmp/query.bin' (FORMAT binary);

SELECT * FROM copy_file_binary_query;

-- A file that is not there is an error, and the target keeps what it had.
COPY copy_file_binary_target
  FROM '/tmp/hyleon-pg-regress/scratch/copy_file_binary/tmp/missing.bin' (FORMAT binary);

SELECT count(*) FROM copy_file_binary_target;

-- A command is not a file this server runs.
COPY copy_file_binary_target FROM PROGRAM 'cat /dev/null' (FORMAT binary);

DROP TABLE copy_file_binary_query;
DROP TABLE copy_file_binary_target;
DROP TABLE copy_file_binary_source;
