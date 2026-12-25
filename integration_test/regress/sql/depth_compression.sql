-- depth_compress_* / depth_decompress_*: RVL, PNG, and FFV1 (ABDEPTH1) depth image codecs
-- Each compress takes one mono16 IMAGE and each decompress returns one, so the geometry travels
-- with the pixels instead of in two more arguments.

-- ---- RVL ---------------------------------------------------------------
SELECT d.width AS w, d.height AS h, hex(d.data) AS pixels
FROM (SELECT depth_decompress_rvl(depth_compress_rvl(
        {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
         'data': '\x00\x00\x01\x00\x02\x00\x03\x00'::BLOB})) AS d);

SELECT octet_length(depth_compress_rvl(
         {'width': 128, 'height': 1, 'step': 256, 'encoding': 'mono16', 'is_bigendian': false,
          'data': repeat('\x00\x00', 128)::BLOB})) < 100 AS sparse_compresses;

-- ---- PNG ---------------------------------------------------------------
SELECT d.width AS w, d.height AS h, hex(d.data) AS pixels
FROM (SELECT depth_decompress_png(depth_compress_png(
        {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
         'data': '\x00\x00\x01\x00\x02\x00\x03\x00'::BLOB})) AS d);

-- PNG is a standard 16-bit grayscale PNG: the 8-byte signature is the PNG magic.
SELECT hex(depth_compress_png(
         {'width': 2, 'height': 1, 'step': 4, 'encoding': 'mono16', 'is_bigendian': false,
          'data': '\x00\x00\x01\x00'::BLOB}))[1:16] = '89504E470D0A1A0A' AS png_magic;

-- ---- FFV1 (ABDEPTH1) ---------------------------------------------------
SELECT d.width AS w, d.height AS h, hex(d.data) AS pixels
FROM (SELECT depth_decompress_ffv1(depth_compress_ffv1(
        {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
         'data': '\x00\x00\x01\x00\x02\x00\x03\x00'::BLOB})) AS d);

-- FFV1 is wrapped in an ABDEPTH1 container whose first 8 bytes are the magic.
SELECT hex(depth_compress_ffv1(
         {'width': 2, 'height': 1, 'step': 4, 'encoding': 'mono16', 'is_bigendian': false,
          'data': '\x00\x00\x01\x00'::BLOB}))[1:16] = '4142444550544831' AS abdepth1_magic;

-- ---- NULL propagation ---------------------------------------------------
SELECT
  (depth_compress_rvl(NULL) IS NULL)::INTEGER AS c_rvl,
  (depth_compress_png(NULL) IS NULL)::INTEGER AS c_png,
  (depth_compress_ffv1(NULL) IS NULL)::INTEGER AS c_ffv1,
  (depth_decompress_rvl(NULL::BLOB) IS NULL)::INTEGER AS d_rvl,
  (depth_decompress_png(NULL::BLOB) IS NULL)::INTEGER AS d_png,
  (depth_decompress_ffv1(NULL::BLOB) IS NULL)::INTEGER AS d_ffv1;

-- ---- Rejections ---------------------------------------------------------
-- A frame that is not mono16 is refused rather than reinterpreted.
SELECT depth_compress_rvl(
  {'width': 2, 'height': 1, 'step': 6, 'encoding': 'rgb8', 'is_bigendian': false,
   'data': '\x00\x00\x00\x00\x00\x00'::BLOB});
-- A payload shorter than its rows is refused.
SELECT depth_compress_rvl(
  {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
   'data': '\x00\x00\x01'::BLOB});
SELECT depth_decompress_rvl(''::BLOB);
SELECT depth_decompress_rvl('\x04\x00\x00\x00\x01\x00\x00\x00'::BLOB);
SELECT depth_compress_png(
  {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
   'data': ''::BLOB});
SELECT depth_decompress_png(''::BLOB);
SELECT depth_compress_ffv1(
  {'width': 4, 'height': 1, 'step': 8, 'encoding': 'mono16', 'is_bigendian': false,
   'data': ''::BLOB});
SELECT depth_decompress_ffv1(''::BLOB);
SELECT depth_decompress_ffv1('ABDEPTH1'::BLOB);
