# Annotating Subtask segments in an mcap episode with a one-sentence Chinese description

This is a minimal implementation: mcap files are loaded into Lance tables with the `mcap_*` UDFs, and
frame sampling, decoding, VLM calls and write-back all run in SQL.

## Files

| File | Purpose |
| --- | --- |
| `import_lance.sql` | Imports one mcap into seven Lance tables (metadata and lossless layers) plus `subtask_annotation`. Variables: `mcap`, `episode_id`. |
| `sampling.sql` | SQL version of the frame-sampling rules (trim 5%, `sample_fps=2.0`, at most 8 frames, keep boundary frames). Variables: `episode_id`, `channel_id`, `start_ns`, `end_ns`. |
| `annotate.sql` | Segment → frame sampling → JPEG decoding → one VLM call → insert into `subtask_annotation` and print the row. Variables are the same as above, plus `segment_id`, `prompt_file`, `system_file`, `schema_file`, `model` and `prompt_hash`. |
| `output_schema.json` | JSON structure the model must return. |

## Usage

```bash
scripts/instance.sh start
episode=/path/to/episode.mcap
episode_id=$(sha256sum "$episode" | cut -d' ' -f1)
scripts/instance.sh psql -v mcap="$episode" -v episode_id="$episode_id" \
  -f docs/examples/subtask-annotation/import_lance.sql

scripts/instance.sh psql \
  -v episode_id="$episode_id" -v channel_id=2 -v segment_id=seg-1 \
  -v start_ns=1793072517191876754 -v end_ns=1793072521191876754 \
  -v prompt_file=/path/to/prompt.txt -v system_file=/path/to/system.txt \
  -v schema_file=docs/examples/subtask-annotation/output_schema.json \
  -v model=your-model -v prompt_hash=... \
  -f docs/examples/subtask-annotation/annotate.sql
```

`prompt_file` and `system_file` supply the user and system messages. Because `ai_eval*` currently
sends only one user message, callers can concatenate the system and user text into a single message.

## Provider configuration

Use one secret per provider and switch providers with `ai_secret`; express provider differences with
`ai_request_options`:

```sql
CREATE PERSISTENT SECRET provider (TYPE ai_provider, api_type 'chat',
  base_url 'https://api.example.com/v1', api_key '…',
  default_model 'your-model');
SET ai_secret='provider';
SET ai_request_options='{"thinking":{"type":"disabled"},"temperature":0}';
```

`api_type 'chat'` uses `chat/completions`; the default `api_type 'openai'` uses the Responses
protocol. For other OpenAI-compatible providers, change only `base_url`, `default_model` and
`ai_request_options`.

## Concurrency: threads, fragments and the AI concurrency limit

DuckDB parallelism is controlled per connection by `SET threads = N` (default 8). A Lance scan is
split into tasks by **fragment**, so with the same `threads` value, a table with only one fragment is
not faster.

The number of rows per fragment on write is controlled by two settings (default 0 means the engine
default, usually one fragment for the whole table):

- `SET lance_max_rows_per_file = 2000;` applies to subsequent INSERT and COPY writes on the session.
- `COPY (...) TO '<path>.lance' (FORMAT LANCE, max_rows_per_file 2000)` applies only to that write.

To measure concurrency, first materialize the segment rows into a table with multiple fragments (see
[`concurrency.sql`](concurrency.sql)). The script takes four psql variables: `episode_id`,
`channel_id`, `lance_path` (a temporary `.lance` path) and `gop_limit` (the number of GOPs to measure;
the example uses 120).

```sql
SET lance_max_rows_per_file = 20;
COPY (SELECT gop_index, segment FROM mcap_video_gop
      WHERE episode_id = :'episode_id' AND channel_id = :channel_id
        AND frame_count >= 7)
  TO '/tmp/segment_gops.lance' (FORMAT LANCE, mode 'overwrite');
SELECT count(*) AS rows, count(DISTINCT rowid >> 32) AS fragments FROM '/tmp/segment_gops.lance';
```

AI calls also follow connection threads: each thread sends one HTTP request, so many segments can
trigger provider 429 responses. Three settings apply per connection and default to a single attempt
with unbounded concurrency:

```sql
SET ai_max_concurrency = 4;
SET ai_retries = 3;
SET ai_retry_backoff_ms = 500;
```

Retries happen after receiving a response: the backoff sleep does not consume the provider's
concurrency budget and does not hold DuckDB locks. `ai_max_concurrency` is process-wide; multiple
connections in the same process share one limit per provider.

## Notes

- GOPs are split on source keyframes: every segment starts with a keyframe, so the segment's leading
  SPS/PPS plus its frames decode independently. The `n` argument to `mcap_video_gops(uri, n)` is only
  checked and can no longer cut through a keyframe interval, which would make the segment
  independently undecodable.
- Frame sampling queries the Lance tables (`mcap_video_frame` / `mcap_topic`); see `sampling.sql`.
  The mcap file is read only during import.
- Lance has no `MAP` type, so `mcap_channel.metadata` is stored as `LIST(STRUCT(key, value))`.
- The example scales frame height to 720 with JPEG quality 85; this run decodes at the original
  resolution, which affects token count and runtime.
