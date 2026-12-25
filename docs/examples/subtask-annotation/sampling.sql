WITH seg AS (
  SELECT frame_index, gop_index, frame_index_in_gop, log_time_ns,
         row_number() OVER (ORDER BY frame_index) - 1 AS ridx, count(*) OVER () AS n,
         (SELECT nominal_fps FROM mcap_topic WHERE episode_id = :'episode_id' AND channel_id = :channel_id) AS fps
  FROM mcap_video_frame
  WHERE episode_id = :'episode_id' AND channel_id = :channel_id
    AND log_time_ns >= :start_ns AND log_time_ns < :end_ns
), bounds AS (
  SELECT min(ridx) AS s, max(ridx) AS e, any_value(n) AS n, any_value(fps) AS fps FROM seg
), trimmed AS (
  SELECT s + CASE WHEN (e - s) >= 8 THEN CAST(round((e - s) * 0.05) AS BIGINT) ELSE 0 END AS s2,
         e - CASE WHEN (e - s) >= 8 THEN CAST(round((e - s) * 0.05) AS BIGINT) ELSE 0 END AS e2,
         fps
  FROM bounds
), counted AS (
  SELECT s2, e2, fps, e2 - s2 + 1 AS total,
         greatest(1, least(e2 - s2 + 1, 8, CAST(round((e2 - s2 + 1) / fps * 2.0) AS BIGINT))) AS cnt
  FROM trimmed
), anchored AS (
  SELECT s2, e2, total, cnt,
         greatest(1, least(CAST(round(greatest(fps, 1.0) * 0.15) AS BIGINT), CAST(round(total * 0.12) AS BIGINT))) AS near
  FROM counted
), picks AS (
  SELECT list_sort(list_distinct(
           CASE WHEN cnt <= 1 THEN [CAST((s2 + total / 2) AS BIGINT)]
                WHEN cnt >= 4 THEN list_concat(
                  list_concat([s2, least(e2, s2 + near)], [greatest(s2, e2 - near), e2]),
                  list_transform(range(1, cnt - 3), lambda i: CAST(round(s2 + (e2 - s2) * i / (cnt - 3)) AS BIGINT)))
                ELSE list_transform(range(0, cnt), lambda i: CAST(round(s2 + i * (total - 1) / (cnt - 1)) AS BIGINT))
           END)) AS pick
  FROM anchored
), numbered AS (
  SELECT unnest(pick) AS ridx, generate_subscripts(pick, 1) - 1 AS ord FROM picks
)
SELECT n.ord, s.frame_index, s.gop_index, s.frame_index_in_gop, s.log_time_ns
FROM seg s JOIN numbered n ON n.ridx = s.ridx
ORDER BY n.ord;
