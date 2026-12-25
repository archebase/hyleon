CREATE OR REPLACE TABLE mcap_episode AS
SELECT :'episode_id' AS episode_id, :'mcap' AS source_uri,
       mcap_profile AS profile, mcap_library AS library,
       recording_start_time_ns AS start_time_ns, recording_end_time_ns AS end_time_ns,
       (SELECT sum(message_count) FROM mcap_topics(:'mcap')) AS message_count,
       NULL::INTEGER AS chunk_size, now() AS imported_at
FROM mcap_episode(:'mcap');

CREATE OR REPLACE TABLE mcap_schema AS
SELECT :'episode_id' AS episode_id, schema_id, name, encoding, data
FROM mcap_schemas(:'mcap');

CREATE OR REPLACE TABLE mcap_channel AS
SELECT :'episode_id' AS episode_id, channel_id, topic, schema_id, message_encoding,
       map_entries(metadata) AS metadata
FROM mcap_channels(:'mcap');

CREATE OR REPLACE TABLE mcap_topic AS
SELECT :'episode_id' AS episode_id, c.channel_id, t.topic,
       CASE WHEN t.schema_name LIKE '%CompressedVideo%' THEN 'video'
            WHEN t.schema_name = 'sensor_msgs/msg/Image' THEN 'image'
            WHEN t.schema_name = 'sensor_msgs/msg/CompressedImage' THEN 'compressed_image'
            WHEN t.schema_name = 'sensor_msgs/msg/Imu' THEN 'imu'
            WHEN t.schema_name LIKE '%Pose%' THEN 'pose'
            WHEN t.schema_name = 'sensor_msgs/msg/CameraInfo' THEN 'camera_info'
            ELSE 'other' END AS family,
       t.message_count, t.first_log_time_ns, t.last_log_time_ns,
       tr.image_width AS width, tr.image_height AS height, tr.nominal_fps
FROM mcap_topics(:'mcap') t
JOIN mcap_channel c ON c.topic = t.topic
LEFT JOIN mcap_video_tracks(:'mcap', 20) tr ON tr.source_topic = t.topic;

CREATE OR REPLACE TABLE mcap_video_gop AS
SELECT :'episode_id' AS episode_id, c.channel_id, g.gop_index, g.frame_count,
       g.starts_with_keyframe, CAST(g.prefix_bytes AS INTEGER) AS prefix_bytes,
       g.gop_start_time_ns AS start_time_ns, g.gop_end_time_ns AS end_time_ns,
       g.segment_data AS segment
FROM mcap_video_gops(:'mcap', 20) g JOIN mcap_channel c ON c.topic = g.source_topic;

CREATE OR REPLACE TABLE mcap_video_frame AS
SELECT :'episode_id' AS episode_id, c.channel_id, f.gop_index, f.frame_index,
       f.frame_index_in_gop, CAST(f.segment_offset AS INTEGER) AS segment_offset,
       f.frame_bytes, f.is_keyframe, f.mcap_log_time_ns AS log_time_ns,
       f.publish_time_ns, f.sequence
FROM mcap_video_frames(:'mcap', 20) f JOIN mcap_channel c ON c.topic = f.source_topic;

CREATE OR REPLACE TABLE mcap_message AS
SELECT :'episode_id' AS episode_id, m.channel_id, m.sequence, m.log_time_ns,
       m.publish_time_ns, m.data
FROM mcap_messages(:'mcap') m
JOIN mcap_topic t ON t.channel_id = m.channel_id AND t.family <> 'video';

CREATE TABLE IF NOT EXISTS subtask_annotation (
  episode_id VARCHAR NOT NULL,
  channel_id INTEGER NOT NULL,
  segment_id VARCHAR NOT NULL,
  start_time_ns BIGINT, end_time_ns BIGINT,
  frame_indices INTEGER[],
  gt JSON, prediction JSON, description VARCHAR,
  status VARCHAR, model VARCHAR, prompt_hash VARCHAR, annotated_at TIMESTAMP);
