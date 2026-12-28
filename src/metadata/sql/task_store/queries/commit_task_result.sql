UPDATE hyleon_task
SET state = $1, result_text = $2, error_message = $3, worker_pod = NULL
WHERE task_id = $4 AND attempt = $5 AND worker_pod = $6 AND state = 'RUNNING'
