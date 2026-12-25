-- recall@10 of the IVF_PQ index path per nprobes, against an exact scan

-- `test/data/ivf_pq_tiny/base.lance` is 2048 uniform pseudo-random vectors in [-1, 1)^16 with an
-- IVF_PQ index (128 partitions, 4 sub-vectors). 128 partitions over 2048 rows is 16 rows per
-- partition, close to k = 10: that, not the partition count alone, is what makes nprobes
-- observable. See GENERATION.md next to the fixture for how it was built.
--
-- The four query vectors are the first four rows of the same generator, written out as
-- literals because the search function takes a constant query:
--
--   vec(i, j) = frac(sin(i * 12.9898 + j * 78.233) * 43758.5453) * 2 - 1

-- Exact groundtruth, computed once on the flat path.
CREATE TEMP TABLE recall_gt AS
  SELECT 0 AS qid, id FROM lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = false
  )
  UNION ALL SELECT 1 AS qid, id FROM lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = false
  )
  UNION ALL SELECT 2 AS qid, id FROM lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = false
  )
  UNION ALL SELECT 3 AS qid, id FROM lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = false
  );

-- Recall rises with nprobes and then stops at 30/40: past that point the missed neighbours
-- are lost to PQ quantization, not to the partition scan. The index training is randomized,
-- so these counts belong to the committed index, not to a fresh one.

SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1
  ) r ON g.qid = 3 AND g.id = r.id);

SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 4
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 4
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 4
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 4
  ) r ON g.qid = 3 AND g.id = r.id);

SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 16
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 16
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 16
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 16
  ) r ON g.qid = 3 AND g.id = r.id);

SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128
  ) r ON g.qid = 3 AND g.id = r.id);

-- refine_factor re-ranks the PQ candidates with exact distances. At nprobes = 128 that
-- recovers every exact neighbour the quantization had pushed out of the top 10.
SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128, refine_factor = 8
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128, refine_factor = 8
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128, refine_factor = 8
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 128, refine_factor = 8
  ) r ON g.qid = 3 AND g.id = r.id);

-- At nprobes = 1 the neighbours were never candidates, so refining changes nothing: refine
-- re-ranks what the scan found, it does not widen the scan.
SELECT
  (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -1.0, -0.6341673, -0.9457904, -0.4611297, -0.57716143, -0.8877145, 0.9498939, -0.75562674, -0.3309509, 0.8399145, 0.45854124, 0.5637248, -0.044964407, -0.44564676, -0.004375681, 0.23738746
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1, refine_factor = 8
  ) r ON g.qid = 0 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.8433808, 0.48016965, -0.8521918, -0.16019998, 0.65081716, -0.68857634, 0.6316441, -0.78462595, 0.946433, -0.4290641, 0.54554796, -0.9834643, -0.4864572, 0.31186473, 0.009700754, -0.79134035
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1, refine_factor = 8
  ) r ON g.qid = 1 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    -0.8855637, 0.12879026, -0.27153543, -0.40705687, 0.077337556, -0.7769677, -0.9284665, 0.8085161, -0.59397626, -0.16945682, 0.99272233, -0.57392496, 0.06606266, 0.9104651, 0.79704297, -0.46419957
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1, refine_factor = 8
  ) r ON g.qid = 2 AND g.id = r.id)
   +   (SELECT count(*)
   FROM recall_gt g
   JOIN lance_vector_search(
    '/tmp/hyleon-pg-regress/lance/test/data/ivf_pq_tiny/base.lance',
    'vec',
    [
    0.11644518, -0.09050148, -0.3295968, 0.80658495, -0.93133616, 0.6205144, -0.95462763, 0.082981065, -0.5355835, 0.01865001, 0.6322173, 0.4551891, 0.9840025, -0.0023057428, 0.474146, -0.68741906
  ]::FLOAT[16],
    k = 10, use_index = true, nprobes = 1, refine_factor = 8
  ) r ON g.qid = 3 AND g.id = r.id);
