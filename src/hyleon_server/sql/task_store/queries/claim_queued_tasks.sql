WITH picked AS (
  SELECT task_id FROM hyleon_task WHERE state = 'QUEUED' ORDER BY task_id FOR UPDATE SKIP LOCKED LIMIT $1::int
)
UPDATE hyleon_task AS t
SET state = 'RUNNING', worker_pod = $2
FROM picked
WHERE t.task_id = picked.task_id AND t.state = 'QUEUED'
RETURNING t.task_id, t.task_type, t.payload, t.state, t.error_message, t.attempt, t.worker_pod
