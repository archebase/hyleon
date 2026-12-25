-- hand_keypoints_smoothness / trajectory_smoothness: temporal-consistency metrics.
-- Both are aggregates over the frames of a stream, so a Lance table feeds them row by row and
-- nothing has to be inlined into the statement. Each returns one row per input frame; unnest
-- turns them back into table rows.

-- trajectory_smoothness: a constant-velocity straight line has no jump, and reports speed.
WITH poses(t_ns, position, orientation) AS (
  VALUES
    (make_timestamp_ns(0),         [0.0, 0.0, 0.0],  [0.0, 0.0, 0.0, 1.0]),
    (make_timestamp_ns(32000000),  [0.01, 0.0, 0.0], [0.0, 0.0, 0.05, 0.999]),
    (make_timestamp_ns(64000000),  [0.02, 0.0, 0.0], [0.0, 0.0, 0.1, 0.995]),
    (make_timestamp_ns(96000000),  [0.03, 0.0, 0.0], [0.0, 0.0, 0.15, 0.989])
)
SELECT round(r.speed, 6) AS speed, (r.cv_jump < 1e-9)::INTEGER AS no_jump
FROM (SELECT unnest(trajectory_smoothness(t_ns, position, orientation)) AS r FROM poses)
WHERE r.frame_index = 1;

-- The same stream read back as rows keeps the shape the old table function produced.
WITH poses(t_ns, position, orientation) AS (
  VALUES
    (make_timestamp_ns(0),         [0.0, 0.0, 0.0],  [0.0, 0.0, 0.0, 1.0]),
    (make_timestamp_ns(32000000),  [0.01, 0.0, 0.0], [0.0, 0.0, 0.05, 0.999]),
    (make_timestamp_ns(64000000),  [0.02, 0.0, 0.0], [0.0, 0.0, 0.1, 0.995]),
    (make_timestamp_ns(96000000),  [0.03, 0.0, 0.0], [0.0, 0.0, 0.15, 0.989])
)
SELECT count(*) AS frames, min(r.frame_index) AS first_frame, max(r.frame_index) AS last_frame
FROM (SELECT unnest(trajectory_smoothness(t_ns, position, orientation)) AS r FROM poses);

-- hand_keypoints_smoothness: a +0.05 translation jump between frames 1 and 2 spikes the residual.
WITH frames(t_ns, keypoints, valid) AS (
  VALUES
    (make_timestamp_ns(0),        [0.0,0.0,0.0,0.003,0.005,0.004,0.006,0.0,0.004,0.009,0.005,0.0,0.012,0.0,0.004,0.015,0.005,0.0,0.018,0.0,0.004,0.021,0.005,0.0,0.024,0.0,0.004,0.027,0.005,0.004,0.03,0.0,0.0,0.033,0.005,0.004,0.036,0.0,0.0,0.039,0.005,0.004,0.042,0.0,0.0,0.045,0.005,0.004,0.048,0.0,0.0,0.051,0.005,0.004,0.054,0.0,0.0,0.057,0.005,0.004,0.06,0.0,0.0], true),
    (make_timestamp_ns(32000000), [0.01,0.0,0.0,0.013,0.005,0.004,0.016,0.0,0.004,0.019,0.005,0.0,0.022,0.0,0.004,0.025,0.005,0.0,0.028,0.0,0.004,0.031,0.005,0.0,0.034,0.0,0.004,0.037,0.005,0.004,0.04,0.0,0.0,0.043,0.005,0.004,0.046,0.0,0.0,0.049,0.005,0.004,0.052,0.0,0.0,0.055,0.005,0.004,0.058,0.0,0.0,0.061,0.005,0.004,0.064,0.0,0.0,0.067,0.005,0.004,0.07,0.0,0.0], true),
    (make_timestamp_ns(64000000), [0.02,0.05,0.0,0.023,0.055,0.004,0.026,0.05,0.004,0.029,0.055,0.0,0.032,0.05,0.004,0.035,0.055,0.0,0.038,0.05,0.004,0.041,0.055,0.0,0.044,0.05,0.004,0.047,0.055,0.004,0.05,0.05,0.0,0.053,0.055,0.004,0.056,0.05,0.0,0.059,0.055,0.004,0.062,0.05,0.0,0.065,0.055,0.004,0.068,0.05,0.0,0.071,0.055,0.004,0.074,0.05,0.0,0.077,0.055,0.004,0.08,0.05,0.0], true),
    (make_timestamp_ns(96000000), [0.03,0.05,0.0,0.033,0.055,0.004,0.036,0.05,0.004,0.039,0.055,0.0,0.042,0.05,0.004,0.045,0.055,0.0,0.048,0.05,0.004,0.051,0.055,0.0,0.054,0.05,0.004,0.057,0.055,0.004,0.06,0.05,0.0,0.063,0.055,0.004,0.066,0.05,0.0,0.069,0.055,0.004,0.072,0.05,0.0,0.075,0.055,0.004,0.078,0.05,0.0,0.081,0.055,0.004,0.084,0.05,0.0,0.087,0.055,0.004,0.09,0.05,0.0], true)
)
SELECT count(*) AS frames, sum((r.max_residual > 1.0)::INTEGER) AS frames_over_one
FROM (SELECT unnest(hand_keypoints_smoothness(t_ns, keypoints, valid)) AS r FROM frames);

-- A keypoint list that is not 63 doubles per frame is rejected.
WITH frames(t_ns, keypoints, valid) AS (
  VALUES
    (make_timestamp_ns(0),        [0.0, 0.0, 0.0], true),
    (make_timestamp_ns(32000000), [1.0, 1.0, 1.0], true)
)
SELECT count(*) FROM (SELECT unnest(hand_keypoints_smoothness(t_ns, keypoints, valid)) FROM frames);
