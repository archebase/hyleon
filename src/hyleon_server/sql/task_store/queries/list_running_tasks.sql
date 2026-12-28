SELECT task_id, task_type, payload, state, error_message, attempt, worker_pod
FROM hyleon_task
WHERE state = 'RUNNING'
