# COPY export: merged mcap / lerobot / zarr

This directory implements two new COPY formats (`FORMAT lerobot` and `FORMAT zarr`); merged mcap is
handled by the existing `FORMAT mcap` in the mcap module. The tests here lock all three down together.
All three formats read and write through the engine's FileSystem, so local paths and `s3://` targets use
the same code path.

Directory layout:

- `include/export_copy.hpp`, `export_copy.cpp`: shared temporary-table row buffering (see below),
  option parsing, and JSON and dtype mapping.
- `lerobot_copy.cpp`: `FORMAT lerobot`.
- `zarr_copy.cpp`: `FORMAT zarr`.
- `export_loader.cpp`, `include/export_loader.hpp`: registration entry point called by
  `physical_ai_extension`.
- `test/*.cpp`: Catch2 suites (`[export_lerobot]`, `[export_zarr]`, `[export_merged_mcap]`).

## Row buffering and row order

The COPY sink delivers rows in chunks, while lerobot writes parquet and zarr writes columnar chunks;
both need the last row before writing. Both formats write rows into a temporary table on a separate
connection (while a CopyFunction executes, the caller's ClientContext lock is held, so statements
cannot run on the same context; the engine also places the temporary table under `temp_directory` so it
does not occupy process memory), then read the rows back in sink order at finalize.

Therefore, row order is the order in which the COPY sink receives rows. An `ORDER BY` inside a
subquery is not guaranteed to survive to the sink (the COPY sink can receive rows in parallel; order is
not part of its contract). **Use the format's own `ORDER_COLUMN` option when you need deterministic
frame order**: the value is the name of a column already selected by the query (a string), and the
export sorts by that column when reading rows back at finalize, for example
`ORDER_COLUMN 'log_time_ns'`. Without it, rows are written in sink order. The option is not named
`ORDER_BY` because the engine treats `ORDER_BY` as its own COPY sort option, which turns the target
into a directory and writes a set of files.

`ORDER_COLUMN` is registered once (`ExportRowOrder::Register`), and value and column-existence
validation also has one implementation (`ExportRowOrder::Bind`). zarr and lerobot share this entry
point, so there is only one error message. Both formats use `ExportRowOrder::Expression` to build the
ordering expression: when supplied, it is the quoted identifier of that column; otherwise it falls back
to `rowid`, which is temporary-table write order, or sink order. The named column must be selected by
the query; otherwise the export fails with
`ORDER_COLUMN names the column <column>, which the COPY query does not select`.

lerobot's `data/chunk-000/file-000.parquet` is determined by one sort: `frame_index` is
`row_number() OVER (ORDER BY <ORDER_COLUMN>) - 1`, and `timestamp` and `index` are derived from
`frame_index`, with rows written in `frame_index` order. All three come from the same row i,
independent of whether the engine preserves an outer sort in the subquery. Each zarr array is read back
once at finalize through `ExportRowOrder`, so under the same `ORDER_COLUMN` the i-th element of both
formats corresponds to the same row.

## FORMAT lerobot (LeRobotDataset v3.0, one episode per COPY)

Input columns are the per-frame features of one episode, and column names are feature names (for
example `"observation.state"` and `"action"`). The export adds five bookkeeping columns:
`episode_index`, `frame_index`, `timestamp`, `index` and `task_index`; selecting these names in the
query is rejected. The official `lerobot >= 0.4` `LeRobotDataset(root=...)` reads the output directly.

- Supported: numeric, boolean and VARCHAR scalar columns; LIST columns of numeric elements (each row
  must have a consistent, non-empty length). Lists of strings are unsupported because LeRobot has no
  "string vector" feature. MAP, STRUCT and BLOB are rejected.
- Feature dtype and shape are inferred automatically: scalar shape is `[1]` and fixed-length list shape
  is `[length]`; each feature includes `fps` in `info.json`.
- **Feature keys are the selected column names, used verbatim without an automatic `observation.`
  prefix** (LeRobotDataset feature names are the column names in the data files). Alias columns in SQL
  when LeRobot keys are needed, for example `slam_pose AS "observation.slam_pose"`.
- Options: `EPISODE_INDEX` (default 0), `FPS` (default 30, must be an integer), `TASK` (default empty
  string), `ROBOT_TYPE`, `INDEX_OFFSET` (default 0, global dataset index start), `SPLIT` (default
  `train`) and `ORDER_COLUMN`.
- v3.0 output (one COPY writes one episode's dataset root):
  `meta/info.json` (`codebase_version` v3.0, path template, features, fps, total counts)
  + `meta/stats.json` (min/max/mean/std/count for numeric and list features, per dimension)
  + `meta/tasks.parquet` (`task_index` and `task` with pandas metadata)
  + `meta/episodes/chunk-000/file-000.parquet` (episode row: length, tasks,
    dataset_from/to_index, data and meta shard indexes, stats for each feature)
  + `data/chunk-000/file-000.parquet` (feature columns plus bookkeeping, written in `ORDER_COLUMN`
    order, where row i is frame i).
- The target is a directory (a local path or `s3://` prefix) without a trailing slash. v3 is not
  backward compatible with v2.1.

Example:

```sql
COPY (
  SELECT "observation.state", action, frame_index
  FROM episode_frames
  WHERE episode_id = '<episode>'
) TO 's3://example-bucket/exports/<episode>/lerobot'
  (FORMAT lerobot, FPS 30, EPISODE_INDEX 0, TASK 'manipulation', ROBOT_TYPE 'humanoid',
   ORDER_COLUMN 'frame_index');
```

Measured check with the official loader: `src/physical_ai/export/test/lerobot_v3_loader_check.py`
(requires `lerobot >= 0.4` and CPU torch; it runs a C++ fixture case to generate a dataset, then reads
it back through `LeRobotDataset`). Installation note: plain `pip install lerobot` pulls several
gigabytes of default CUDA nvidia dependencies; install the CPU build of `torch<2.11` first (for
example `pip install torch --index-url https://download.pytorch.org/whl/cpu`) and then lerobot to skip
them. `lerobot/datasets` in lerobot 0.4.x is a namespace package; the script supports direct module
imports.

## FORMAT zarr (zarr v2)

One COPY writes one zarr group, and **the target root is the group**: `.zgroup` and `.zattrs` are
written directly at the target root, each input column becomes an array directory with the column name,
and there is no extra nested subgroup. Each input column becomes one array:

- Numeric and boolean scalar columns: a 1-D array with chunk shape `[CHUNK_ROWS]` and chunk keys 0, 1, ….
- Numeric list columns: a 2-D array (consistent length per row) with chunk shape
  `[CHUNK_ROWS, length]` and chunk keys 0.0, 1.0, ….
- VARCHAR columns: fixed-width Unicode with dtype `"<U<max code points>"`, UTF-32LE code units inside
  each chunk; NULL is written as an empty string.
- Numeric NULL is written as 0 (0.0 for floats, false for booleans), and `.zarray` `fill_value` is
  0/0.0/false/null accordingly.
- MAP, STRUCT and BLOB are rejected.
- Array node names default to column names. Names containing a slash, starting with a dot, or containing
  characters outside `[A-Za-z0-9_.-]` are renamed to `column_<i>_<sanitized>`; the mapping from original
  name to node name is stored in the group's `.zattrs`.
- Options: `CHUNK_ROWS` (default 1024), `ORDER_COLUMN` (selected column name used for ordering),
  `COMPRESSION 'zstd'` (uncompressed by default) and `COMPRESSION_LEVEL 1–22` (default 3).
- When compression is enabled, each chunk is compressed with zstd and `.zarray`'s `compressor` is
  written as `{"id": "zstd", "level": N}`; readers need zstandard/numcodecs to decode it. `CHUNK_ROWS`
  and compression level affect only storage and read cost, not row order or values.
- Do not use engine-level `ORDER_BY`, `PER_THREAD_OUTPUT` or `PARTITION_BY` with lerobot or zarr: the
  engine turns COPY into directory output, creates `data_0`, `data_1` files under the target, and
  passes those paths to the format. Both formats report an explicit error and suggest `ORDER_COLUMN`.
- Each array's `.zattrs` includes `_ARRAY_DIMENSIONS` (`["frame"]` or `["frame", "feature"]`), so
  xarray can open it directly.

Example:

```sql
COPY (
  SELECT sequence, log_time_ns,
         [frame_bytes::DOUBLE, frame_index::DOUBLE]::DOUBLE[] AS "observation.state"
  FROM mcap_video_frame
  WHERE episode_id = '<episode>'
) TO 's3://example-bucket/exports/<episode>/zarr'
  (FORMAT zarr, CHUNK_ROWS 1024, COMPRESSION 'zstd', COMPRESSION_LEVEL 5,
   ORDER_COLUMN 'log_time_ns');
```

## merged mcap (existing FORMAT mcap; implementation unchanged, supported path locked down)

This form was measured on an object-storage catalog: join schema and channel information per row so a
multi-topic export does not create an empty-schema channel for every row automatically.

```sql
COPY (
  SELECT c.topic, m.data, m.log_time_ns, m.publish_time_ns, m.sequence,
         s.name AS schema_name, s.encoding AS schema_encoding, s.data AS schema_data,
         c.message_encoding, c.metadata AS channel_metadata
  FROM mcap_message m
  JOIN mcap_channel c ON c.episode_id = m.episode_id AND c.channel_id = m.channel_id
  JOIN mcap_schema s  ON s.episode_id = c.episode_id AND s.schema_id = c.schema_id
  WHERE m.episode_id = '<episode>'
) TO 's3://example-bucket/exports/<episode>/merged.mcap'
  (FORMAT mcap, PROFILE 'rosbag2', LIBRARY 'hyleon');
```

Key points:

- Select `schema_name`, `schema_encoding`, `schema_data` and `message_encoding`. Without them the
  writer turns each topic into a channel with a new schema.
- Rows must include `channel_metadata` (`c.metadata AS channel_metadata`, MAP or
  `LIST<STRUCT(key,value)>`). Channel identity is topic + message_encoding + schema + metadata; when a
  row lacks metadata, the writer does not treat it as the channel declared in CHANNELS and creates a
  separate channel for those rows (10 channels became 18 in a measured run).
- To preserve source channel IDs or channels with no messages, use the `CHANNELS '<sql>'` option
  (result columns: `channel_id`, `topic`, `schema_id`, `schema_name`, `schema_encoding`, `schema_data`,
  `message_encoding` and optional `metadata`). The statement runs on a separate connection; qualify
  table names (for example `analytics.mcap_channel`) and inline the episode condition in the string,
  doubling single quotes.
- Do not wrap the full message stream in a global `ORDER BY`: 84k rows × blob can hit the memory limit;
  set `SET memory_limit='12GB'` when necessary.
- To map topic names back to a standard vocabulary, use `TOPIC_MAP`: the value is a JSON object subset
  (`{"/ab/cam_0/rgb/compressed":"/camera/front/image/compressed"}`; only string keys and values are
  supported, with escapes limited to `\"` and `\\`). The mapping applies to channels declared in
  CHANNELS and to every message row; unmatched topics are kept verbatim, and at the end of COPY a
  one-line notice lists the unmatched topics. Invalid JSON, numeric values or empty topics report an
  error with a byte position.

## s3:// targets and credentials

All three formats use the engine FileSystem; writing to S3 is configured the same way as writing
parquet to S3 with DuckDB:

- Configure the `[object_storage]` section of the Hyleon configuration file (`endpoint_url`,
  `region`, `access_key_id`, `secret_access_key`, `path_style_access`, `allow_http`); the server and
  Python SDK register the S3 secret from that section and disable DuckDB's environment-variable S3
  discovery. `CREATE SECRET (TYPE s3, ...)` also works.
- S3-compatible object storage uses virtual-hosted style by default; set `path_style_access = true`
  for path-style access.
- Credentials for reading a Lance catalog are separate (catalog configuration / Lance secret) and do
  not affect the COPY target.

## Idempotence

- `FORMAT mcap` has `MCAP_APPEND true/false` (default false). DuckDB's generic `APPEND` does not
  control mcap appends; mcap uses its own `MCAP_APPEND`.
- lerobot and zarr have no `APPEND` / `IF NOT EXISTS`: rerunning overwrites files with the same name
  but leaves extra chunks from the previous run. For reproducible output, delete the target prefix
  first or export to a new prefix.

## Verification

```bash
# Unit and regression suites
./build/release/hyleon_tests "[export_lerobot]"
./build/release/hyleon_tests "[export_zarr]"
./build/release/hyleon_tests "[export_merged_mcap]"
```
