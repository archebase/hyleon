-- Dynamic table discovery in attached LANCE directory namespace

COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s)
TO '/tmp/hyleon-pg-regress/scratch/namespace_dynamic_discovery/tmp/nsroot_dynamic/dynamic_before_attach.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_dynamic_discovery/tmp/nsroot_dynamic' AS ns_namespace_dynamic_discovery (TYPE LANCE);

SELECT count(*) FROM ns_namespace_dynamic_discovery.public.dynamic_before_attach;

COPY (SELECT 1::BIGINT AS id UNION ALL SELECT 2::BIGINT AS id)
TO '/tmp/hyleon-pg-regress/scratch/namespace_dynamic_discovery/tmp/nsroot_dynamic/dynamic_after_attach.lance' (FORMAT lance, mode 'overwrite');

SELECT count(*) FROM ns_namespace_dynamic_discovery.public.dynamic_after_attach;

SHOW TABLES FROM ns_namespace_dynamic_discovery.public;

DETACH ns_namespace_dynamic_discovery;
