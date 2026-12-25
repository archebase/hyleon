-- The file form of COPY follows PostgreSQL's defaults: a CSV file has no header line unless the
-- statement asks for one. The file is read and written by the query engine, whose reader sniffs
-- whether a header is there and whose writer puts one in front, so a file whose first line is data
-- lost that line on the way in and a written file gained one.

-- The fixture holds a header line and two rows; PostgreSQL reads all three lines as data.
CREATE TABLE copy_file_lines (id VARCHAR, note VARCHAR);

COPY copy_file_lines FROM '/tmp/hyleon-pg-regress/copy/rows.csv' (FORMAT csv);

SELECT count(*) FROM copy_file_lines;

SELECT * FROM copy_file_lines ORDER BY id;

-- A written file starts with data as well.
CREATE TABLE copy_file_numbers (id INTEGER, note VARCHAR);

INSERT INTO copy_file_numbers VALUES (1, 'a'), (2, 'b');

COPY copy_file_numbers TO '/tmp/hyleon-pg-regress/scratch/copy_file_defaults/tmp/out.csv' (FORMAT csv);

CREATE TABLE copy_file_back (id VARCHAR, note VARCHAR);

COPY copy_file_back FROM '/tmp/hyleon-pg-regress/scratch/copy_file_defaults/tmp/out.csv' (FORMAT csv);

SELECT * FROM copy_file_back ORDER BY id;

-- The legacy option list reads the same way: no parenthesis, and no header line unless asked.
TRUNCATE copy_file_lines;

COPY copy_file_lines FROM '/tmp/hyleon-pg-regress/copy/rows.csv' CSV;

SELECT count(*) FROM copy_file_lines;

TRUNCATE copy_file_lines;

COPY copy_file_lines FROM '/tmp/hyleon-pg-regress/copy/rows.csv' CSV DELIMITER ',';

SELECT count(*) FROM copy_file_lines;

TRUNCATE copy_file_lines;

COPY copy_file_lines FROM '/tmp/hyleon-pg-regress/copy/rows.csv' CSV HEADER;

SELECT count(*) FROM copy_file_lines;

-- A statement that names HEADER keeps what it asked for, in both directions.
COPY copy_file_numbers TO '/tmp/hyleon-pg-regress/scratch/copy_file_defaults/tmp/with_header.csv' (FORMAT csv, HEADER true);

CREATE TABLE copy_file_header (id VARCHAR, note VARCHAR);

COPY copy_file_header FROM '/tmp/hyleon-pg-regress/scratch/copy_file_defaults/tmp/with_header.csv' (FORMAT csv, HEADER true);

SELECT * FROM copy_file_header ORDER BY id;

DROP TABLE copy_file_header;
DROP TABLE copy_file_back;
DROP TABLE copy_file_numbers;
DROP TABLE copy_file_lines;
