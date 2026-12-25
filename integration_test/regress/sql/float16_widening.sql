-- Float16 (FloatingPoint(HALF)) columns are transparently widened to Float32 on read, including inside struct / list / fixed-size-list.
-- Fixture: test/data/float16_fixture.lance — regenerate with
-- test/scripts/gen_float16_fixture.py (requires pylance + pyarrow).

ATTACH '/tmp/hyleon-pg-regress/lance/test/data' AS ns_float16_widening (TYPE LANCE);

-- --- Schema: every HALF occurrence surfaces as FLOAT --------------------------

SELECT
  typeof(id),
  typeof(half_scalar),
  typeof(half_vec),
  typeof(half_list),
  typeof(half_struct),
  typeof(half_in_list)
FROM ns_float16_widening.public.float16_fixture LIMIT 1;

-- --- Scalar ------------------------------------------------------------------

SELECT id, half_scalar FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- --- FixedSizeList<HALF> -----------------------------------------------------

SELECT id, half_vec FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- --- Variable-size List<HALF> ------------------------------------------------

SELECT id, half_list FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- --- Struct<HALF, FLOAT>: widening happens element-wise inside the struct ----

SELECT id, half_struct FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- Struct field projection exercises the nested ArrowToDuckDB path.
SELECT id, half_struct.half FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- --- List<Struct<HALF>>: struct-inside-list ----------------------------------

SELECT id, half_in_list FROM ns_float16_widening.public.float16_fixture ORDER BY id;

-- Map<Utf8, Float16> is covered at the schema-conversion layer in the
-- lance-spark Scala test — Lance's Rust writer does not yet encode that
-- shape, so it cannot be round-tripped through a sqllogic fixture.

-- --- Pushdown paths ----------------------------------------------------------

-- Exec path (filter pushdown) goes through a different batch loader but the
-- same conversion hook.
SELECT id, half_scalar FROM ns_float16_widening.public.float16_fixture WHERE id = 2;

-- Projection-only scan: verifies single-column widening.
SELECT half_scalar FROM ns_float16_widening.public.float16_fixture WHERE half_scalar > 0 ORDER BY id;

-- --- Write-path guard --------------------------------------------------------

-- The catalog widens HALF to FLOAT so SELECT works, but writes would silently
-- widen the on-disk storage. INSERT/UPDATE/MERGE must refuse until narrowing
-- on write is implemented.

INSERT INTO ns_float16_widening.public.float16_fixture
VALUES (99, 1.0, [1.0, 2.0, 3.0], [1.0], {'half': 1.0, 'f32': 1.0}, []);

UPDATE ns_float16_widening.public.float16_fixture SET half_scalar = 0 WHERE id = 0;

-- The namespace holds a checked-in location, and a read write catalog keeps the location registered
-- until it is detached; leaving it attached is what makes the next file that opens the same tree
-- fail with "already belongs to database".
DETACH ns_float16_widening;
