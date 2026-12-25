-- COPY through psql's own client side implementation: the rows travel over the wire in the text,
-- CSV and binary formats, and come back the same way. The directory is created by the runner; the
-- path is absolute so it does not depend on where psql was started.
CREATE TABLE corpus_copy (id INTEGER, note VARCHAR);
\copy corpus_copy FROM '/tmp/hyleon-pg-regress/copy/rows.csv' WITH (FORMAT csv, HEADER true)
COPY corpus_copy TO STDOUT WITH (FORMAT csv, HEADER false);
SELECT * FROM corpus_copy ORDER BY id;
\copy corpus_copy TO '/tmp/hyleon-pg-regress/copy/out.csv' WITH (FORMAT csv)
\copy corpus_copy TO '/tmp/hyleon-pg-regress/copy/out.bin' WITH (FORMAT binary)
TRUNCATE corpus_copy;
\copy corpus_copy FROM '/tmp/hyleon-pg-regress/copy/out.bin' WITH (FORMAT binary)
SELECT * FROM corpus_copy ORDER BY id;
DROP TABLE corpus_copy;
