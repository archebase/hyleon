-- Boolean column predicates on a Lance dataset keep boolean semantics and push down

COPY (
  SELECT
    1::BIGINT AS id,
    true AS is_key_frame,
    false AS is_deleted,
    100::BIGINT AS ts
  UNION ALL
  SELECT 2, false, false, 200
  UNION ALL
  SELECT 3, true, true, 300
  UNION ALL
  SELECT 4, NULL::BOOLEAN, false, 400
  UNION ALL
  SELECT 5, false, NULL::BOOLEAN, 500
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' (FORMAT lance, mode 'overwrite');

SELECT 1;

SELECT count(*) AS bare FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame;

SELECT count(*) AS eq_true FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame = true;

SELECT count(*) AS eq_one FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame = 1;

SELECT count(*) filter (where is_key_frame) AS agg_filter FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance';

SELECT count(*) AS bare_not FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE NOT is_key_frame;

SELECT count(*) AS eq_false FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame = false;

SELECT count(*) AS eq_zero FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame = 0;

SELECT count(*) AS cols_and FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame AND is_deleted;

SELECT count(*) AS cols_or FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame OR is_deleted;

SELECT count(*) AS not_and FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE NOT is_key_frame AND is_deleted;

SELECT id FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame AND ts > 150 ORDER BY id;

SELECT id FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame OR ts = 500 ORDER BY id;

SELECT count(*) AS null_rows FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame IS NULL;

SELECT count(*) AS not_null_rows FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame IS NOT NULL;

EXPLAIN (FORMAT JSON) SELECT id FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame;

EXPLAIN (FORMAT JSON) SELECT id FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame = true;

EXPLAIN (FORMAT JSON) SELECT id FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_boolean/tmp/bool_pushdown.lance' WHERE is_key_frame AND ts > 150;
