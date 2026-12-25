CREATE OR REPLACE TEMP TABLE seg_picks AS
SELECT * FROM segment_frames(
  (SELECT f.episode_id, f.channel_id, f.frame_index, f.gop_index, f.frame_index_in_gop,
          f.log_time_ns, t.nominal_fps
   FROM mcap_video_frame f JOIN mcap_topic t USING (episode_id, channel_id)),
  :'episode_id', :channel_id, :start_ns, :end_ns, 0.05, 8, 2.0);

CREATE OR REPLACE TEMP TABLE seg_images AS
WITH max_dim AS (
  SELECT CASE WHEN height >= width THEN 720
              ELSE CAST(ceil(720.0 * width / height) AS INTEGER) END AS value
  FROM mcap_topic
  WHERE episode_id = :'episode_id' AND channel_id = :channel_id
)
SELECT p.ord, p.frame_index,
       unnest(decode_h264_frames(g.segment, [p.frame_index_in_gop], 'jpeg',
                                 max_dim.value, 85)) AS jpeg
FROM seg_picks p
JOIN mcap_video_gop g
  ON g.episode_id = :'episode_id' AND g.channel_id = :channel_id AND g.gop_index = p.gop_index
CROSS JOIN max_dim;

CREATE OR REPLACE TEMP TABLE seg_result AS
WITH images AS (
  SELECT list(jpeg ORDER BY ord) AS imgs,
         list(frame_index ORDER BY ord) AS frame_indices
  FROM seg_images
), system_text AS (
  SELECT content FROM read_text(:'system_file')
), annotated AS (
  SELECT frame_indices,
         ai_eval_json_with_img(
           (SELECT content FROM read_text(:'schema_file')),
           '{0}',
           (SELECT content FROM read_text(:'prompt_file')),
           imgs,
           {'system':(system_text.content)}) AS prediction
  FROM images, system_text
)
SELECT * FROM annotated;

INSERT INTO subtask_annotation
SELECT :'episode_id' AS episode_id,
       :channel_id AS channel_id,
       :'segment_id' AS segment_id,
       :start_ns AS start_time_ns,
       :end_ns AS end_time_ns,
       frame_indices,
       NULL::JSON AS gt,
       prediction,
       prediction->>'description' AS description,
       CASE WHEN prediction->>'description' IS NULL THEN 'FAILED' ELSE 'PASS' END AS status,
       :'model' AS model,
       :'prompt_hash' AS prompt_hash,
       now() AS annotated_at
FROM seg_result;

SELECT segment_id, status, description
FROM subtask_annotation
WHERE segment_id = :'segment_id';
