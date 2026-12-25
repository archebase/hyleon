-- Exec pushdown must not drop a function that wraps an aggregate output

COPY (
  SELECT 'g1'::VARCHAR AS grp, 'BANANA'::VARCHAR AS name
  UNION ALL SELECT 'g1', 'APPLE'
  UNION ALL SELECT 'g2', 'ZEBRA'
  UNION ALL SELECT 'g2', 'YAK'
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_post_projection/tmp/exec_pushdown_post_projection.lance' (FORMAT lance, mode 'overwrite');

-- The control table runs the same aggregation through DuckDB's own execution.
CREATE TABLE ctl_exec_pushdown_post_projection AS
  SELECT * FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_post_projection/tmp/exec_pushdown_post_projection.lance';

-- ORDER BY the group key builds the projection that wraps the aggregate output.
SELECT grp, lower(min(name)) AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_post_projection/tmp/exec_pushdown_post_projection.lance' GROUP BY grp ORDER BY grp;

SELECT grp, lower(min(name)) AS s
FROM ctl_exec_pushdown_post_projection GROUP BY grp ORDER BY grp;

SELECT grp, upper(min(name)) AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_post_projection/tmp/exec_pushdown_post_projection.lance' GROUP BY grp ORDER BY grp;

SELECT grp, upper(min(name)) AS s
FROM ctl_exec_pushdown_post_projection GROUP BY grp ORDER BY grp;

SELECT grp, min(name) || '!' AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_post_projection/tmp/exec_pushdown_post_projection.lance' GROUP BY grp ORDER BY grp;

SELECT grp, min(name) || '!' AS s
FROM ctl_exec_pushdown_post_projection GROUP BY grp ORDER BY grp;
