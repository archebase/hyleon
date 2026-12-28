UPDATE hyleon_task
SET state = 'QUEUED', worker_pod = NULL, attempt = attempt + 1
WHERE task_id = $1 AND attempt = $2 AND state = 'RUNNING'
  AND (($3 = '' AND worker_pod IS NULL) OR worker_pod = $3)
