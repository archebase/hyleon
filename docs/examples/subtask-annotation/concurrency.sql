\timing on

SET threads = 8;
SET lance_max_rows_per_file = 20;

COPY (
  SELECT gop_index, segment
  FROM mcap_video_gop
  WHERE episode_id = :'episode_id'
    AND channel_id = :channel_id
    AND frame_count >= 7
  ORDER BY gop_index
  LIMIT :gop_limit
) TO :'lance_path' (FORMAT LANCE, mode 'overwrite');

SELECT count(*) AS rows, count(DISTINCT rowid >> 32) AS fragments FROM :'lance_path';

SET threads = 1;
SELECT count(*) AS frames, sum(octet_length(f)) AS bytes
FROM (
  SELECT unnest(decode_h264_frames(segment, [0, 1, 2, 3, 4, 5, 6], 'jpeg', 720, 85)) AS f
  FROM :'lance_path'
) t;

SET threads = 8;
SELECT count(*) AS frames, sum(octet_length(f)) AS bytes
FROM (
  SELECT unnest(decode_h264_frames(segment, [0, 1, 2, 3, 4, 5, 6], 'jpeg', 720, 85)) AS f
  FROM :'lance_path'
) t;
