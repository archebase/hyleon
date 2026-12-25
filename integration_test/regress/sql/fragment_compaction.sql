-- pg_class.fragments_json caches the current manifest's fragments; reading after a new version
-- refreshes the cache. OPTIMIZE TABLE ... FRAGMENTS accepts a literal id list or a WHERE
-- predicate and rewrites only the selected fragments. Setup OPTIMIZE calls flush MemWAL without
-- fragment compaction so the test can build a deterministic multi-fragment manifest.

CREATE DATABASE frag_compaction_db LOCATION '/tmp/hyleon-pg-regress/scratch/fragment_compaction/frag_compaction_db';

USE frag_compaction_db;

CREATE TABLE public.events (id BIGINT, label VARCHAR);

INSERT INTO public.events VALUES (1, 'a');

OPTIMIZE TABLE public.events WITH (fragment_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count,
       json_extract(fragments_json, '$[0].disk_bytes') IS NOT NULL AS first_has_disk_bytes
FROM pg_catalog.pg_class WHERE oid = 'public.events'::regclass;

INSERT INTO public.events VALUES (2, 'b');

OPTIMIZE TABLE public.events WITH (fragment_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count,
       json_extract_string(fragments_json, '$[1].fragment_id') AS second_fragment_id
FROM pg_catalog.pg_class WHERE oid = 'public.events'::regclass;

CREATE TABLE public.literal_events (id BIGINT, label VARCHAR);

INSERT INTO public.literal_events VALUES (1, 'a');

OPTIMIZE TABLE public.literal_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.literal_events VALUES (2, 'b');

OPTIMIZE TABLE public.literal_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.literal_events VALUES (3, 'c');

OPTIMIZE TABLE public.literal_events WITH (fragment_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count
FROM pg_catalog.pg_class WHERE oid = 'public.literal_events'::regclass;

OPTIMIZE TABLE public.literal_events FRAGMENTS [0, 1] WITH (mem_wal_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count,
       json_extract_string(fragments_json, '$[0].fragment_id') AS first_fragment_id,
       json_extract_string(fragments_json, '$[1].fragment_id') AS second_fragment_id
FROM pg_catalog.pg_class WHERE oid = 'public.literal_events'::regclass;

CREATE TABLE public.where_events (id BIGINT, label VARCHAR);

INSERT INTO public.where_events VALUES (1, 'a');

OPTIMIZE TABLE public.where_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.where_events VALUES (2, 'b');

OPTIMIZE TABLE public.where_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.where_events VALUES (3, 'c');

OPTIMIZE TABLE public.where_events WITH (fragment_compaction = false, index_maintenance = false);

OPTIMIZE TABLE public.where_events FRAGMENTS WHERE fragment_id < 2 WITH (mem_wal_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count,
       json_extract_string(fragments_json, '$[0].fragment_id') AS first_fragment_id,
       json_extract_string(fragments_json, '$[1].fragment_id') AS second_fragment_id
FROM pg_catalog.pg_class WHERE oid = 'public.where_events'::regclass;

CREATE TABLE public.expr_events (id BIGINT, label VARCHAR);

INSERT INTO public.expr_events VALUES (1, 'a');

OPTIMIZE TABLE public.expr_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.expr_events VALUES (2, 'b');

OPTIMIZE TABLE public.expr_events WITH (fragment_compaction = false, index_maintenance = false);

INSERT INTO public.expr_events VALUES (3, 'c');

OPTIMIZE TABLE public.expr_events WITH (fragment_compaction = false, index_maintenance = false);

OPTIMIZE TABLE public.expr_events FRAGMENTS WHERE expr_events.fragment_id IN (0, 1) AND NOT (abs(num_rows) < 0) AND fragment_id BETWEEN 0 AND 1 AND disk_bytes IS NOT NULL WITH (mem_wal_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count,
       json_extract_string(fragments_json, '$[0].fragment_id') AS first_fragment_id,
       json_extract_string(fragments_json, '$[1].fragment_id') AS second_fragment_id
FROM pg_catalog.pg_class WHERE oid = 'public.expr_events'::regclass;

OPTIMIZE TABLE public.events FRAGMENTS [] WITH (mem_wal_compaction = false, index_maintenance = false);

OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 0 WITH (mem_wal_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count
FROM pg_catalog.pg_class WHERE oid = 'public.events'::regclass;

OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes > 0 WITH (mem_wal_compaction = false, index_maintenance = false);

SELECT json_array_length(fragments_json) AS fragment_count
FROM pg_catalog.pg_class WHERE oid = 'public.events'::regclass;

\set VERBOSITY sqlstate
OPTIMIZE TABLE public.events FRAGMENTS;
OPTIMIZE TABLE public.events FRAGMENTS [1.5];
OPTIMIZE TABLE public.events FRAGMENTS WHERE unknown_field = 1;
OPTIMIZE TABLE public.events FRAGMENTS WHERE fragment_id IN (SELECT 1);
OPTIMIZE TABLE public.events FRAGMENTS [999999] WITH (mem_wal_compaction = false, index_maintenance = false);
\set VERBOSITY default

USE hyleon;

DROP DATABASE frag_compaction_db;

PURGE DATABASE frag_compaction_db;
