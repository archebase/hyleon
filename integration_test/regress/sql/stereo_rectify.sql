-- stereo_rectify: pinhole (radtan) and fisheye (equidistant) stereo rectification.
-- Takes two IMAGE frames and two CAMERA_INFO calibrations, returns STRUCT(left_rect, right_rect)
-- as IMAGE values. The baseline between the cameras comes from the projection matrices.

-- A 16x16 grayscale pair rectifies to the same size (pinhole).
SELECT octet_length(s.left_rect.data) AS left_len, octet_length(s.right_rect.data) AS right_len
FROM (SELECT stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, -10.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  'pinhole') AS s);

-- A fisheye (equidistant) model takes 4 distortion coefficients and still rectifies.
SELECT octet_length(s.left_rect.data) AS left_len
FROM (SELECT stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'distortion_model': 'equidistant',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0]},
  {'width': 16, 'height': 16, 'distortion_model': 'equidistant',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, -10.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0]},
  'fisheye') AS s);

-- Two frames of different sizes are rejected.
SELECT stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 8, 'height': 8, 'step': 8, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 64)::BLOB},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, -10.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  'pinhole');

-- An intrinsics list that is not 9 doubles is rejected.
SELECT stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob', 'k': [100.0, 0.0, 8.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, -10.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  'pinhole');

-- A projection matrix that is not 12 doubles is rejected, because the baseline lives in it.
SELECT stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  'pinhole');

-- A NULL calibration yields NULL (not an error).
SELECT (stereo_rectify(
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  {'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false,
   'data': repeat('\x80', 256)::BLOB},
  NULL,
  {'width': 16, 'height': 16, 'distortion_model': 'plumb_bob',
   'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0],
   'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
   'p': [100.0, 0.0, 8.0, -10.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0],
   'd': [0.0, 0.0, 0.0, 0.0, 0.0]},
  'pinhole') IS NULL)::INTEGER AS null_result;
