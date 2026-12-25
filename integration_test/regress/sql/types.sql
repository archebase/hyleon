-- What a client sees for each type the engine maps into a PostgreSQL result column: psql renders
-- the value from the text format the server chose, so this pins the mapping and the rendering
-- together.
SELECT 1::int2 AS i2, 2::int4 AS i4, 3::int8 AS i8;
SELECT 1.5::float4 AS f4, 2.5::float8 AS f8, 3.25::numeric(4, 2) AS numeric_value;
SELECT true AS t, false AS f, NULL::boolean AS unknown_bool;
SELECT 'plain'::text AS t, 'v'::varchar AS v;
SELECT '2024-02-29'::date AS d, '2024-02-29 12:34:56'::timestamp AS ts,
       '12:34:56'::time AS tm;
SELECT '{"a": 1}'::json AS j,
       '6f1b7b1e-1c0e-4b6a-9b3f-3f9f0f9b1e1c'::uuid AS u;
SELECT ARRAY[1, 2, 3] AS ints, ARRAY['a', 'b'] AS strings;
SELECT ARRAY[1, NULL, 3] AS with_null;
SELECT NULL AS nothing;
SELECT length('héllo') AS characters;
SELECT 1 = 1 AS eq, 1 <> 2 AS ne, NULL IS NULL AS is_null;
