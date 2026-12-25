-- A column declared as a UUID or a JSON document keeps that type. The storage layout is only what
-- the value happens to look like - sixteen bytes, a document - and the declaration travels next to
-- it. Losing the declaration turns every read into text and every append into a schema mismatch.

ATTACH '/tmp/hyleon-pg-regress/scratch/typed_storage/typed_storage_ns' AS ts_typed_storage (TYPE LANCE);

CREATE TABLE ts_typed_storage.typed (u UUID, j JSON, n BIGINT);

INSERT INTO ts_typed_storage.typed VALUES ('11111111-2222-3333-4444-555555555555', '{"a":1}', 7);

-- The declared type is what the column reports, whatever a value is stored as.
SELECT typeof(u) || '|' || typeof(j) FROM ts_typed_storage.typed;

-- And the values are the ones written, document and uuid text included.
SELECT u::VARCHAR || '|' || (j ->> 'a') || '|' || n::VARCHAR FROM ts_typed_storage.typed;

-- A second write appends to the same dataset: the schema is the same one.
INSERT INTO ts_typed_storage.typed VALUES ('22222222-3333-4444-5555-666666666666', '{"b":[1,2]}', 8);

SELECT count(*) FROM ts_typed_storage.typed;

SELECT j ->> 'b' FROM ts_typed_storage.typed WHERE n = 8;

DROP TABLE ts_typed_storage.typed;

DETACH ts_typed_storage;
