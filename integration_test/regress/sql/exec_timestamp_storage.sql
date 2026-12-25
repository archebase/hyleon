-- A timestamp with a time zone is an instant. The session's zone decides how a literal is read and
-- how a value renders; it used to decide what the dataset stored, so a range predicate answered with
-- a window shifted by the zone offset and a second zone could not append at all.

SET TimeZone = 'Asia/Shanghai';
CREATE TABLE timestamp_storage_events (n BIGINT, ts TIMESTAMPTZ);
INSERT INTO timestamp_storage_events VALUES
  (1, TIMESTAMPTZ '2024-06-01 01:00:00+08'),
  (2, TIMESTAMPTZ '2024-06-01 09:00:00+08'),
  (3, TIMESTAMPTZ '2024-06-01 17:00:00+08'),
  (4, TIMESTAMPTZ '2024-06-01 23:00:00+08'),
  (5, TIMESTAMPTZ '2024-06-02 00:00:00+08');

-- A window and a point both answer for the instants they name.
SELECT count(*) FROM timestamp_storage_events
 WHERE ts BETWEEN TIMESTAMPTZ '2024-06-01 00:00:00+08' AND TIMESTAMPTZ '2024-06-02 00:00:00+08';
SELECT n FROM timestamp_storage_events WHERE ts = TIMESTAMPTZ '2024-06-02 00:00:00+08';

-- A session in another zone appends to the same dataset: the schema is the same one.
SET TimeZone = 'UTC';
INSERT INTO timestamp_storage_events VALUES (6, TIMESTAMPTZ '2024-06-03 00:00:00+08');
SELECT count(*) FROM timestamp_storage_events;

-- A value is the instant it was written as, whichever spelling names it.
SELECT n FROM timestamp_storage_events WHERE ts = TIMESTAMPTZ '2024-06-01 09:00:00+08';
SELECT n FROM timestamp_storage_events WHERE ts = TIMESTAMPTZ '2024-06-01 01:00:00+00';

RESET TimeZone;
DROP TABLE timestamp_storage_events;
