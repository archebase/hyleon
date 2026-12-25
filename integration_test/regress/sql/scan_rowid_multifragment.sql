-- rowid point lookups must address rows of every fragment

-- Lance keeps handing out new fragment ids across overwrites, and this test asserts the exact row
-- addresses of a two-fragment dataset, so start from a directory that holds no dataset.
COPY (SELECT 1::BIGINT AS id)
TO '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp' AS rowid_multifragment_ns_scan_rowid_multifragment (TYPE LANCE);

DROP TABLE rowid_multifragment_ns_scan_rowid_multifragment.public.rowid_multifragment;

DETACH rowid_multifragment_ns_scan_rowid_multifragment;

-- Two fragments. Fragment 0 holds row offsets 0..2; fragment 1 holds the row addresses
-- 4294967296..4294967298 (fragment_id << 32 | row_offset).
COPY (SELECT i::BIGINT AS id FROM range(0, 3) t(i))
TO '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT (i + 3)::BIGINT AS id FROM range(0, 3) t(i))
TO '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' (FORMAT lance, mode 'append');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance';

-- Context: a full scan reports the addresses of both fragments.
SELECT CAST(rowid AS BIGINT), id FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' ORDER BY rowid;

-- Equality, IN and the `_rowid` spelling must find rows in the second fragment.
SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' WHERE rowid = 4294967296;

SELECT CAST(rowid AS BIGINT), id FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance'
WHERE rowid = 4294967298;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance'
WHERE rowid IN (4294967296, 4294967298);

SELECT CAST(_rowid AS BIGINT), id FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance'
WHERE _rowid = 4294967297;

-- Range predicates and point lookups must agree on the same rows.
SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' WHERE rowid >= 4294967296;

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/scan_rowid_multifragment/tmp/rowid_multifragment.lance' WHERE rowid < 4294967296;
