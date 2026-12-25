-- MemWAL historical migration entry point

CREATE DATABASE mw_migrate LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_migrate/mw_migrate';

COPY (SELECT 1::BIGINT AS id UNION ALL SELECT 2::BIGINT) TO '/tmp/hyleon-pg-regress/scratch/mem_wal_migrate/hist.lance' (FORMAT lance, mode 'create');
CREATE TABLE mw_migrate.public.hist LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_migrate/hist.lance';

ALTER TABLE mw_migrate.public.hist ENABLE MEM_WAL;
ALTER TABLE mw_migrate.public.hist ENABLE MEM_WAL;
SELECT id FROM mw_migrate.public.hist ORDER BY id;

COPY (SELECT 1::BIGINT AS id, ['a', 'b']::VARCHAR[] AS tags, {'name': 'old', 'n': 1} AS meta)
  TO '/tmp/hyleon-pg-regress/scratch/mem_wal_migrate/hist_complex.lance' (FORMAT lance, mode 'create');
CREATE TABLE mw_migrate.public.hist_complex LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_migrate/hist_complex.lance';
ALTER TABLE mw_migrate.public.hist_complex ENABLE MEM_WAL;
INSERT INTO mw_migrate.public.hist_complex VALUES (2, ['c'], {'name': 'new', 'n': 2});
SELECT id, tags, meta FROM mw_migrate.public.hist_complex ORDER BY id;
OPTIMIZE TABLE mw_migrate.public.hist_complex;
SELECT id, tags, meta FROM mw_migrate.public.hist_complex ORDER BY id;

CREATE TABLE mw_migrate.public.map_hist (id BIGINT, attrs MAP(VARCHAR, BIGINT));
ALTER TABLE mw_migrate.public.map_hist ENABLE MEM_WAL;

DROP DATABASE mw_migrate;
PURGE DATABASE mw_migrate;
