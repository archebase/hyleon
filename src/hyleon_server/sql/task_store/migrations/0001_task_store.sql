CREATE TABLE IF NOT EXISTS hyleon_task (
  task_id TEXT PRIMARY KEY,
  task_type TEXT NOT NULL,
  payload BYTEA NOT NULL,
  state TEXT NOT NULL,
  error_message TEXT,
  attempt INTEGER NOT NULL DEFAULT 1,
  worker_pod TEXT
);
