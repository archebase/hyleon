INSERT INTO hyleon_task(task_id, task_type, payload, state, error_message, attempt, worker_pod)
VALUES($1, $2, $3, $4, $5, $6, $7)
