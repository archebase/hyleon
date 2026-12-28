SELECT task_id, state, result_text, error_message
FROM hyleon_task
WHERE task_id = ANY($1::text[])
ORDER BY task_id
