-- ATTACH TYPE LANCE namespace mapping

ATTACH '/tmp/hyleon-pg-regress/lance/test/data' AS ns_namespace_attach (TYPE LANCE);

SELECT count(*) FROM ns_namespace_attach.public.test_data;

SELECT name FROM ns_namespace_attach.public.test_data WHERE age > 30 ORDER BY name;

DETACH ns_namespace_attach;
