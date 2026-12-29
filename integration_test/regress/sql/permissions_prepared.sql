\set VERBOSITY verbose

CREATE DATABASE perm_prep_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_prepared/db';
CREATE TABLE perm_prep_db.public.events AS SELECT * FROM (VALUES (1,'one'),(2,'two'),(3,'three')) v(id,label);
CREATE TABLE perm_prep_db.public.truncate_target AS SELECT * FROM (VALUES (1,'one'),(2,'two')) v(id,label);
CREATE ROLE perm_prep_reader LOGIN;
CREATE ROLE perm_prep_writer LOGIN;
CREATE ROLE perm_prep_truncator LOGIN;

GRANT SELECT ON TABLE perm_prep_db.public.events TO perm_prep_reader;
GRANT INSERT, UPDATE, DELETE ON TABLE perm_prep_db.public.events TO perm_prep_writer;
GRANT TRUNCATE ON TABLE perm_prep_db.public.truncate_target TO perm_prep_truncator;
GRANT USAGE ON SCHEMA perm_prep_db.public TO perm_prep_reader;
GRANT USAGE ON SCHEMA perm_prep_db.public TO perm_prep_writer;
GRANT USAGE ON SCHEMA perm_prep_db.public TO perm_prep_truncator;

\c - perm_prep_reader
PREPARE perm_select AS SELECT count(*) FROM perm_prep_db.public.events;
EXECUTE perm_select;
\! psql -X -q -U hyleon -d hyleon -c 'REVOKE USAGE ON SCHEMA perm_prep_db.public FROM perm_prep_reader'
EXECUTE perm_select;
\! psql -X -q -U hyleon -d hyleon -c 'GRANT USAGE ON SCHEMA perm_prep_db.public TO perm_prep_reader'
EXECUTE perm_select;
\! psql -X -q -U hyleon -d hyleon -c 'REVOKE SELECT ON TABLE perm_prep_db.public.events FROM perm_prep_reader'
EXECUTE perm_select;
\! psql -X -q -U hyleon -d hyleon -c 'GRANT SELECT ON TABLE perm_prep_db.public.events TO perm_prep_reader'
EXECUTE perm_select;
\c - perm_prep_writer
PREPARE perm_truncate_denied AS TRUNCATE TABLE perm_prep_db.public.events;
PREPARE perm_insert AS INSERT INTO perm_prep_db.public.events VALUES (4, 'four');
EXECUTE perm_insert;
PREPARE perm_update AS UPDATE perm_prep_db.public.events SET label = 'changed' WHERE id = 1;
EXECUTE perm_update;
PREPARE perm_delete AS DELETE FROM perm_prep_db.public.events WHERE id >= 3;
EXECUTE perm_delete;
PREPARE perm_merge AS MERGE INTO perm_prep_db.public.events USING (SELECT 1::BIGINT AS id, 'merged'::VARCHAR AS label) AS s ON perm_prep_db.public.events.id = s.id WHEN MATCHED THEN UPDATE SET label = s.label WHEN NOT MATCHED THEN INSERT (id, label) VALUES (s.id, s.label);
\! psql -X -q -U hyleon -d hyleon -c 'REVOKE INSERT, UPDATE, DELETE ON TABLE perm_prep_db.public.events FROM perm_prep_writer'
EXECUTE perm_insert;
EXECUTE perm_update;
EXECUTE perm_delete;
MERGE INTO perm_prep_db.public.events USING (SELECT 1::BIGINT AS id, 'merged'::VARCHAR AS label) AS s ON perm_prep_db.public.events.id = s.id WHEN MATCHED THEN UPDATE SET label = s.label WHEN NOT MATCHED THEN INSERT (id, label) VALUES (s.id, s.label);
\! psql -X -q -U hyleon -d hyleon -c "UPDATE perm_prep_db.public.events SET label = 'reset' WHERE id = 1"
\! psql -X -q -U hyleon -d hyleon -c "INSERT INTO perm_prep_db.public.events VALUES (9, 'nine')"
EXECUTE perm_update;
EXECUTE perm_delete;
BEGIN;
INSERT INTO perm_prep_db.public.events VALUES (10, 'ten');
SELECT 1;
ROLLBACK;
\c - hyleon
SELECT id, label FROM perm_prep_db.public.events ORDER BY id;

\c - perm_prep_truncator
PREPARE perm_truncate_only AS TRUNCATE TABLE perm_prep_db.public.truncate_target;
\c - hyleon
GRANT DELETE ON TABLE perm_prep_db.public.truncate_target TO perm_prep_truncator;
\c - perm_prep_truncator
PREPARE perm_truncate AS TRUNCATE TABLE perm_prep_db.public.truncate_target;
EXECUTE perm_truncate;
\! psql -X -q -U hyleon -d hyleon -c "INSERT INTO perm_prep_db.public.truncate_target SELECT * FROM (VALUES (3,'three'),(4,'four')) v(id,label)"
\! psql -X -q -U hyleon -d hyleon -c 'REVOKE DELETE ON TABLE perm_prep_db.public.truncate_target FROM perm_prep_truncator'
EXECUTE perm_truncate;
\c - hyleon
SELECT id, label FROM perm_prep_db.public.truncate_target ORDER BY id;

DROP DATABASE perm_prep_db;
PURGE DATABASE perm_prep_db;
DROP ROLE perm_prep_reader;
DROP ROLE perm_prep_writer;
DROP ROLE perm_prep_truncator;
