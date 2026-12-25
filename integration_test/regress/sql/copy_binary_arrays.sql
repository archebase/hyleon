-- The binary format names a type for every field, and an element of a list that is absent travels as
-- a field with no bytes. The list those elements go into is the one the column declared, so reading
-- it back has to keep that type: an element with none of its own used to fail the cast and end the
-- session.

CREATE TABLE copy_binary_arrays_source (id INTEGER, c BIGINT[]);

INSERT INTO copy_binary_arrays_source VALUES
  (1, ARRAY[NULL, 5]::BIGINT[]), (2, ARRAY[NULL]::BIGINT[]), (3, ARRAY[7, NULL]::BIGINT[]);

\copy copy_binary_arrays_source TO '/tmp/hyleon-pg-regress/scratch/copy_binary_arrays/tmp/arrays.bin' WITH (FORMAT binary)

CREATE TABLE copy_binary_arrays_target (id INTEGER, c BIGINT[]);

\copy copy_binary_arrays_target FROM '/tmp/hyleon-pg-regress/scratch/copy_binary_arrays/tmp/arrays.bin' WITH (FORMAT binary)

SELECT count(*) FROM copy_binary_arrays_target;

SELECT id, c::text FROM copy_binary_arrays_target ORDER BY id;

-- A list of text travels the binary format too. The payload names the element type rather than the
-- column's declaration, which matters because PostgreSQL writes 25 for a text element where this
-- server writes 1043: the two name one array type, and the elements are what the column holds.
CREATE TABLE copy_binary_text_source (v TEXT[]);

INSERT INTO copy_binary_text_source VALUES (ARRAY['a', 'b']::TEXT[]);

\copy copy_binary_text_source TO '/tmp/hyleon-pg-regress/scratch/copy_binary_arrays/tmp/texts.bin' WITH (FORMAT binary)

CREATE TABLE copy_binary_text_target (v VARCHAR[]);

\copy copy_binary_text_target FROM '/tmp/hyleon-pg-regress/scratch/copy_binary_arrays/tmp/texts.bin' WITH (FORMAT binary)

SELECT v::text FROM copy_binary_text_target;

DROP TABLE copy_binary_text_target;
DROP TABLE copy_binary_text_source;
DROP TABLE copy_binary_arrays_target;
DROP TABLE copy_binary_arrays_source;
