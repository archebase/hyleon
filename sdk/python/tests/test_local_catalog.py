"""Local metadata backend: create a catalog, write, reopen read-only."""

import pytest

import hyleon


def _create_catalog(connection, lake):
    connection.sql(f"CREATE DATABASE IF NOT EXISTS exp LOCATION '{lake}'")
    connection.sql("USE exp")
    connection.sql("CREATE SCHEMA IF NOT EXISTS s")
    connection.sql("CREATE TABLE IF NOT EXISTS s.msg (seq BIGINT, kind VARCHAR, payload BLOB)")
    connection.execute("INSERT INTO exp.s.msg VALUES (?, ?, ?)", [1, "imu", b"\x00\x01\x02"])


def test_create_write_read_local_catalog(tmp_path, local_connection, prepared_api):
    lake = tmp_path / "exp.lance"
    _create_catalog(local_connection, lake)
    table = local_connection.sql("SELECT seq, kind, payload FROM exp.s.msg")
    assert table.to_pylist() == [{"seq": 1, "kind": "imu", "payload": b"\x00\x01\x02"}]
    assert (lake / "s" / "msg.lance").is_dir()


def test_reopen_catalog_read_only_without_catalog_id(tmp_path, library_path, prepared_api):
    lake = tmp_path / "exp.lance"
    metadata = tmp_path / "metadata.duckdb"
    first = hyleon.connect(
        profile="local",
        metadata_path=str(metadata),
        temp_directory=str(tmp_path / "tmp"),
        threads=1,
        role="hyleon",
        password="hyleon-local-password",
        library_path=library_path,
    )
    try:
        _create_catalog(first, lake)
    finally:
        first.close()

    second = hyleon.connect(
        profile="local",
        metadata_path=str(metadata),
        temp_directory=str(tmp_path / "tmp"),
        threads=1,
        role="hyleon",
        password="hyleon-local-password",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": True}],
        library_path=library_path,
    )
    try:
        assert second.catalogs[0].name == "exp"
        assert second.sql("SELECT count(*) AS c FROM exp.s.msg").to_pylist() == [{"c": 1}]
        with pytest.raises(hyleon.PermissionException) as caught:
            second.execute("INSERT INTO exp.s.msg VALUES (2, 'imu', NULL)")
        assert "read only" in str(caught.value).lower()
    finally:
        second.close()


def test_catalog_listing_matches_attached_catalog(tmp_path, local_connection):
    lake = tmp_path / "listed.lance"
    local_connection.sql(f"CREATE DATABASE IF NOT EXISTS listed LOCATION '{lake}'")
    local_connection.sql("USE listed")
    local_connection.sql("CREATE SCHEMA IF NOT EXISTS s")
    local_connection.sql("CREATE TABLE IF NOT EXISTS s.t (a INTEGER)")
    tables = local_connection.sql(
        "SELECT table_schema, table_name FROM information_schema.tables "
        "WHERE table_catalog = 'listed'"
    )
    assert tables.to_pylist() == [{"table_schema": "s", "table_name": "t"}]
