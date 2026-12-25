-- fMP4 frame decode SQL function tests

WITH parts AS (
  SELECT init.content AS init, fragment.content AS fragment
  FROM read_blob('/tmp/hyleon-pg-regress/video/test/data/init.mp4') AS init, read_blob('/tmp/hyleon-pg-regress/video/test/data/fragment.m4s') AS fragment
),
decoded AS (
  SELECT
    decode_fmp4_frame(init, fragment, 0) AS first_frame,
    decode_fmp4_frames(init, fragment, [0, 2, 4]) AS sampled_frames
  FROM parts
)
SELECT
  starts_with(hex(first_frame), 'FFD8FF')::INTEGER,
  (octet_length(first_frame) > 100)::INTEGER,
  list_count(sampled_frames),
  (list_min(list_transform(sampled_frames, lambda img: octet_length(img))) > 100)::INTEGER,
  (decode_fmp4_frame(NULL::BLOB, NULL::BLOB, 0) IS NULL)::INTEGER
FROM decoded;

SELECT decode_fmp4_frame('abc'::BLOB, 'def'::BLOB, 0);

WITH parts AS (
  SELECT fragment.content AS fragment
  FROM read_blob('/tmp/hyleon-pg-regress/video/test/data/fragment.m4s') AS fragment
)
SELECT decode_fmp4_frame(''::BLOB, fragment, 0)
FROM parts;

WITH parts AS (
  SELECT init.content AS init
  FROM read_blob('/tmp/hyleon-pg-regress/video/test/data/init.mp4') AS init
)
SELECT decode_fmp4_frame(init, ''::BLOB, 0)
FROM parts;

WITH parts AS (
  SELECT init.content AS init, fragment.content AS fragment
  FROM read_blob('/tmp/hyleon-pg-regress/video/test/data/init.mp4') AS init, read_blob('/tmp/hyleon-pg-regress/video/test/data/fragment.m4s') AS fragment
)
SELECT decode_fmp4_frame(init, fragment, -1)
FROM parts;
