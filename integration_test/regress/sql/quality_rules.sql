-- The P0 data-quality rule metrics: the values an external profile compares against its thresholds.
--
-- Every query is deterministic: fixed VALUES, an ORDER BY when a scan returns rows, and rounded
-- floats. The aggregates take the profile value where the metric itself needs it (a tolerance or a
-- nominal rate); the caller keeps every other threshold.

-- frame_rate_stats: 4 frames at 30 fps, then a dropped frame.
WITH frames(t) AS (VALUES (0.0::DOUBLE), (1.0 / 30), (2.0 / 30), (3.0 / 30)),
     metrics AS (SELECT frame_rate_stats(t, 0.2) AS r FROM frames)
SELECT r.rows,
       round(r.dt_median_s, 9) AS dt_median_s,
       round(r.fps_median, 6) AS fps_median,
       round(r.fps_effective, 6) AS fps_effective,
       round(r.dt_outlier_ratio, 9) AS dt_outlier_ratio
FROM metrics;

WITH frames(t) AS (VALUES (0.0::DOUBLE), (1.0 / 30), (2.0 / 30), (10.0 / 30)),
     metrics AS (SELECT frame_rate_stats(t, 0.2) AS r FROM frames)
SELECT r.rows, round(r.dt_outlier_ratio, 9) AS dt_outlier_ratio
FROM metrics;

-- A two-frame stream has no rate; only the row count is reported.
WITH frames(t) AS (VALUES (0.0::DOUBLE), (1.0 / 30)),
     metrics AS (SELECT frame_rate_stats(t, 0.2) AS r FROM frames)
SELECT r.rows, r.fps_median IS NULL OR isnan(r.fps_median) AS fps_missing
FROM metrics;

-- timestamp_axis_stats: the seconds axis and one nanosecond frame column agree.
WITH frames(t, ns) AS (
  VALUES
    (0.0::DOUBLE, 1000000000::BIGINT),
    (1.0 / 30, 1033333333::BIGINT),
    (2.0 / 30, 1066666666::BIGINT),
    (3.0 / 30, 1100000000::BIGINT)
),
     metrics AS (SELECT timestamp_axis_stats(t, ns, 0.5) AS r FROM frames)
SELECT r.rows,
       r.non_monotonic,
       r.ns_regressions,
       r.over_tolerance,
       round(r.fps, 6) AS fps,
       round(r.tolerance_ms, 6) AS tolerance_ms,
       round(r.max_deviation_ms, 6) AS max_deviation_ms,
       round(r.p99_deviation_ms, 6) AS p99_deviation_ms
FROM metrics;

-- A repeated frame makes the seconds axis non-monotonic and the nanosecond column regress.
WITH frames(t, ns) AS (
  VALUES
    (0.0::DOUBLE, 1000000000::BIGINT),
    (1.0 / 30, 1033333333::BIGINT),
    (1.0 / 30, 1033333333::BIGINT)
),
     metrics AS (SELECT timestamp_axis_stats(t, ns, 0.5) AS r FROM frames)
SELECT r.non_monotonic, r.first_non_monotonic, r.ns_regressions, r.over_tolerance
FROM metrics;

-- stamp_pair_delta: left/right frame timestamps 1 ms apart at frame 2.
WITH frames(l, r) AS (
  VALUES
    (1000000::BIGINT, 1000000::BIGINT),
    (2000000::BIGINT, 2000000::BIGINT),
    (3000000::BIGINT, 4000000::BIGINT),
    (4000000::BIGINT, 4000000::BIGINT)
),
     metrics AS (SELECT stamp_pair_delta(l, r) AS r FROM frames)
SELECT r.rows,
       round(r.p50_ms, 6) AS p50_ms,
       round(r.p95_ms, 6) AS p95_ms,
       round(r.max_ms, 6) AS max_ms,
       r.worst_frame_index
FROM metrics;

-- index_continuity: frame 2 of the data and frame 1 of the source are out of step.
WITH frames(i, s) AS (
  VALUES (0::BIGINT, 0::BIGINT), (1::BIGINT, 2::BIGINT), (5::BIGINT, 2::BIGINT), (3::BIGINT, 3::BIGINT)
),
     metrics AS (SELECT index_continuity(i, s) AS r FROM frames)
SELECT r.rows,
       r.frame_index_mismatches,
       r.first_bad_frame,
       r.source_frame_index_mismatches,
       r.first_bad_source_frame,
       r.has_source
FROM metrics;

-- A stream that does not declare source.frame_index leaves the source counters at zero.
WITH frames(i, s) AS (VALUES (0::BIGINT, NULL::BIGINT), (1::BIGINT, NULL::BIGINT)),
     metrics AS (SELECT index_continuity(i, s) AS r FROM frames)
SELECT r.frame_index_mismatches, r.source_frame_index_mismatches, r.has_source
FROM metrics;

-- sample_rate_stats: 1001 samples at 1 kHz over one second.
WITH imu(t) AS (SELECT (i * 1000000)::BIGINT FROM generate_series(0, 1000) t(i)),
     metrics AS (SELECT sample_rate_stats(t, 1000.0) AS r FROM imu)
SELECT r.samples,
       r.ranges,
       r.usable_ranges,
       round(r.measured_hz, 6) AS measured_hz,
       round(r.missing_ratio, 9) AS missing_ratio
FROM metrics;

-- adjacent_duplicate_stats: row 1 repeats row 0, row 2 differs.
WITH samples(v) AS (
  VALUES ([1.0, 2.0, 3.0]::DOUBLE[]), ([1.0, 2.0, 3.0]::DOUBLE[]), ([1.0, 2.0, 4.0]::DOUBLE[])
),
     metrics AS (SELECT adjacent_duplicate_stats(v) AS r FROM samples)
SELECT r.rows, r.adjacent_pairs, r.duplicates FROM metrics;

-- timestamp_coverage: the IMU stream starts and ends exactly on the episode window.
WITH imu(t) AS (SELECT (1000000000 + i * 1000000000)::BIGINT FROM generate_series(0, 4) t(i)),
     metrics AS (SELECT timestamp_coverage(t, 1000000000::BIGINT, 5000000000::BIGINT) AS r FROM imu)
SELECT r.samples, r.ranges, round(r.head_gap_ms, 3) AS head_gap_ms, round(r.tail_gap_ms, 3) AS tail_gap_ms
FROM metrics;

-- stamp_spread: frame 1 has one role only and is skipped; frame 2 is 20 ms out of tolerance.
WITH frames(v, d, p) AS (
  VALUES
    (1000000000::BIGINT, 1001000000::BIGINT, NULL::BIGINT),
    (2000000000::BIGINT, NULL::BIGINT, NULL::BIGINT),
    (3000000000::BIGINT, 3020000000::BIGINT, 3000000000::BIGINT)
),
     metrics AS (SELECT stamp_spread(v, d, p, 10.0) AS r FROM frames)
SELECT r.rows, r.exceeded, round(r.max_spread_ms, 3) AS max_spread_ms, round(r.p95_spread_ms, 3) AS p95_spread_ms
FROM metrics;

-- The same aggregates read a lerobot-v3 episode parquet: one file, ten frames at 30 fps.
COPY (
  SELECT i::BIGINT AS frame_index,
         (1700000000.0 + i / 30.0)::DOUBLE AS timestamp,
         (1700000000000000000 + i * 33333333)::BIGINT AS "timestamp_ns.frame.left",
         (1700000000000000000 + i * 33333333 + 200000)::BIGINT AS "timestamp_ns.frame.right"
  FROM generate_series(0, 9) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/data.parquet' (FORMAT parquet);

WITH metrics AS (
  SELECT frame_rate_stats(timestamp, 0.2) AS r
  FROM read_parquet('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/data.parquet')
)
SELECT r.rows, round(r.fps_median, 3) AS fps_median, round(r.fps_effective, 3) AS fps_effective,
       round(r.dt_outlier_ratio, 6) AS dt_outlier_ratio
FROM metrics;

WITH metrics AS (
  SELECT timestamp_axis_stats(timestamp, "timestamp_ns.frame.left", 0.5) AS r
  FROM read_parquet('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/data.parquet')
)
SELECT r.non_monotonic, r.ns_regressions, r.over_tolerance, round(r.max_deviation_ms, 6) AS max_deviation_ms
FROM metrics;

WITH metrics AS (
  SELECT stamp_pair_delta("timestamp_ns.frame.left", "timestamp_ns.frame.right") AS r
  FROM read_parquet('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/data.parquet')
)
SELECT round(r.p50_ms, 6) AS p50_ms, round(r.max_ms, 6) AS max_ms, r.worst_frame_index
FROM metrics;

-- video_probe: remux the Annex-B fixture into an mp4 and read the container back.
COPY (
  SELECT u.data AS data
  FROM (
    SELECT unnest(h264_access_units((SELECT content FROM read_blob('/tmp/hyleon-pg-regress/video/test/data/frames.h264')))) AS u
  )
  ORDER BY u.frame_index
) TO '/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/frames.mp4' (FORMAT mp4, FPS 30);

SELECT stream_index, codec, width, height, pixel_format, frame_count,
       round(fps, 3) AS fps, round(duration_s, 3) AS duration_s
FROM video_probe('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/frames.mp4')
ORDER BY stream_index;

-- The merged-with-depth contract rules read an mcap the writer produces here: 10 contract topics,
-- one camera_info message each and 90 messages per high-frequency channel at 30 Hz over ~3 s.
COPY (
  SELECT c.topic,
         'payload'::BLOB AS data,
         (i * 33333333)::BIGINT AS log_time_ns,
         (i + 1)::BIGINT AS sequence,
         c.schema_name,
         'ros2msg' AS schema_encoding,
         'schema'::BLOB AS schema_data,
         'cdr' AS message_encoding
  FROM (VALUES
    ('/sensors/cam_0/camera_info_raw', 'sensor_msgs/msg/CameraInfo', 1),
    ('/sensors/cam_1/camera_info_raw', 'sensor_msgs/msg/CameraInfo', 1),
    ('/sensors/cam_0/image_raw/h264', 'foxglove.CompressedVideo', 90),
    ('/sensors/cam_1/image_raw/h264', 'foxglove.CompressedVideo', 90),
    ('/sensors/cam_0/depth/compressed', 'sensor_msgs/msg/CompressedImage', 90),
    ('/sensors/head/pose', 'geometry_msgs/msg/PoseStamped', 90),
    ('/sensors/left_hand/pose_3d', 'geometry_msgs/msg/PoseArray', 90),
    ('/sensors/right_hand/pose_3d', 'geometry_msgs/msg/PoseArray', 90),
    ('/sensors/left_hand/pose_2d', 'example_msgs/msg/HandKeypoints2D', 90),
    ('/sensors/right_hand/pose_2d', 'example_msgs/msg/HandKeypoints2D', 90)
  ) c(topic, schema_name, messages)
  CROSS JOIN generate_series(0, 89) t(i)
  WHERE i < c.messages
) TO '/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap'
  (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon');

-- merged_topic_presence / merged_schema_binding: the summary names every contract topic.
WITH contract(topic, schema_name) AS (
  VALUES
    ('/sensors/cam_0/camera_info_raw', 'sensor_msgs/msg/CameraInfo'),
    ('/sensors/cam_1/camera_info_raw', 'sensor_msgs/msg/CameraInfo'),
    ('/sensors/cam_0/image_raw/h264', 'foxglove.CompressedVideo'),
    ('/sensors/cam_1/image_raw/h264', 'foxglove.CompressedVideo'),
    ('/sensors/cam_0/depth/compressed', 'sensor_msgs/msg/CompressedImage'),
    ('/sensors/head/pose', 'geometry_msgs/msg/PoseStamped'),
    ('/sensors/left_hand/pose_3d', 'geometry_msgs/msg/PoseArray'),
    ('/sensors/right_hand/pose_3d', 'geometry_msgs/msg/PoseArray'),
    ('/sensors/left_hand/pose_2d', 'example_msgs/msg/HandKeypoints2D'),
    ('/sensors/right_hand/pose_2d', 'example_msgs/msg/HandKeypoints2D')
),
     found AS (
  SELECT topic, schema_name FROM mcap_topics('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
)
SELECT count(*) AS contract_topics,
       count(f.topic) AS present_topics,
       count(*) FILTER (WHERE coalesce(f.schema_name, '') <> c.schema_name) AS schema_mismatches
FROM contract c LEFT JOIN found f USING (topic);

-- merged_topic_naming / merged_channel_encoding.
SELECT count(*) AS topics,
       count(*) FILTER (WHERE NOT regexp_matches(topic, '^/sensors/[^/]+/[^/]+(/[^/]+)?$')) AS invalid_names
FROM mcap_topics('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap');

SELECT count(*) AS channels,
       count(*) FILTER (WHERE message_encoding NOT IN ('protobuf', 'cdr')) AS invalid_encodings
FROM mcap_channels('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap');

-- merged_metadata_count: each camera_info channel carries exactly one message.
SELECT count(*) AS camera_info_channels, min(message_count) AS min_messages, max(message_count) AS max_messages
FROM mcap_topics('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
WHERE topic LIKE '%/camera_info_raw';

-- merged_message_count: every high-frequency channel is within [floor(T*29), ceil(T*31)].
WITH duration AS (
  SELECT recording_end_time_ns - recording_start_time_ns AS ns
  FROM mcap_episode('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
),
     counts AS (
  SELECT message_count
  FROM mcap_topics('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
  WHERE topic NOT LIKE '%/camera_info_raw'
)
SELECT (SELECT round(ns / 1e9, 3) FROM duration) AS duration_s,
       (SELECT floor(ns / 1e9 * 29)::BIGINT FROM duration) AS min_messages,
       (SELECT ceil(ns / 1e9 * 31)::BIGINT FROM duration) AS max_messages,
       min(message_count) AS channel_min,
       max(message_count) AS channel_max
FROM counts;

-- merged_within_viewpoint_count / merged_across_viewpoint_count.
WITH counts AS (
  SELECT topic, message_count
  FROM mcap_topics('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
)
SELECT (SELECT max(message_count) - min(message_count) FROM counts
        WHERE topic IN ('/sensors/cam_0/image_raw/h264', '/sensors/cam_1/image_raw/h264',
                        '/sensors/cam_0/depth/compressed')) AS within_viewpoint_delta,
       (SELECT max(message_count) - min(message_count) FROM counts
        WHERE topic IN ('/sensors/head/pose', '/sensors/left_hand/pose_3d',
                        '/sensors/right_hand/pose_3d', '/sensors/left_hand/pose_2d',
                        '/sensors/right_hand/pose_2d')) AS across_viewpoint_delta;

-- merged_log_time_monotonic.
WITH deltas AS (
  SELECT log_time_ns - lag(log_time_ns) OVER (PARTITION BY topic ORDER BY log_time_ns) AS delta
  FROM mcap_messages('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
)
SELECT count(*) FILTER (WHERE delta < 0) AS regressions FROM deltas;

-- merged_sequence_continuity.
WITH messages AS (
  SELECT topic, sequence,
         sequence - lag(sequence) OVER (PARTITION BY topic ORDER BY sequence) AS delta
  FROM mcap_messages('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
)
SELECT count(*) FILTER (WHERE delta IS NOT NULL AND delta <> 1) AS breaks,
       min(sequence) AS first_sequence
FROM messages;

-- merged_stereo_alignment: cam_0 and cam_1 frames are logged at the same instant.
WITH frames AS (
  SELECT topic, log_time_ns, row_number() OVER (PARTITION BY topic ORDER BY log_time_ns) AS rn
  FROM mcap_messages('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
  WHERE topic IN ('/sensors/cam_0/image_raw/h264', '/sensors/cam_1/image_raw/h264')
),
     pairs AS (
  SELECT a.log_time_ns AS left_ns, b.log_time_ns AS right_ns
  FROM frames a
  JOIN frames b ON b.rn = a.rn AND b.topic LIKE '%cam_1%'
  WHERE a.topic LIKE '%cam_0%'
)
SELECT round(max(abs(left_ns - right_ns)) / 1e6, 3) AS max_delta_ms FROM pairs;

-- merged_within_viewpoint_sync: the video, depth and head-pose roles of one frame share a log time.
WITH frames AS (
  SELECT topic, log_time_ns, row_number() OVER (PARTITION BY topic ORDER BY log_time_ns) AS rn
  FROM mcap_messages('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
  WHERE topic IN ('/sensors/cam_0/image_raw/h264', '/sensors/cam_1/image_raw/h264',
                  '/sensors/cam_0/depth/compressed', '/sensors/head/pose')
),
     spreads AS (
  SELECT rn, max(log_time_ns) - min(log_time_ns) AS spread_ns FROM frames GROUP BY rn
)
SELECT round(max(spread_ns) / 1e6, 3) AS max_spread_ms FROM spreads;

-- merged_frequency_stability: the per-channel rate over the whole stream.
SELECT topic, round((count(*) - 1) / ((max(log_time_ns) - min(log_time_ns)) / 1e9), 3) AS measured_hz
FROM mcap_messages('/tmp/hyleon-pg-regress/scratch/quality_rules/tmp/merged.mcap')
GROUP BY topic
HAVING count(*) > 1
ORDER BY topic;
