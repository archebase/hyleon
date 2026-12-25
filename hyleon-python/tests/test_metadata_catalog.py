"""Metadata-registry catalogs: attach statements and registry resolution."""

from types import SimpleNamespace

import pytest

from hyleon._connection import Connection, _attach_statement
from hyleon._errors import ConfigurationError
from hyleon._profiles import Catalog


def test_attach_statement_carries_the_registry_id():
    statement = _attach_statement(Catalog(name="ego", location="s3://bucket/ego", catalog_id=21))
    assert "HYLEON_CATALOG_ID 21" in statement
    assert "LANCE_READ_ONLY true" in statement
    assert "s3://bucket/ego" in statement


def test_attach_statement_without_id_keeps_the_path_form():
    statement = _attach_statement(Catalog(name="ego", location="s3://bucket/ego"))
    assert "HYLEON_CATALOG_ID" not in statement
    assert "TYPE LANCE" in statement


def _registry_connection(rows):
    connection = object.__new__(Connection)
    connection._config = SimpleNamespace(metadata_backend="postgres")
    table = SimpleNamespace(to_pylist=lambda: rows)
    connection.queries = []

    def record(sql, params=None):
        connection.queries.append((sql, params))
        return table

    connection.sql = record
    return connection


def test_resolve_catalog_uses_the_registry_row():
    connection = _registry_connection([{"id": 21, "location": "s3://bucket/ego"}])
    resolved = Connection._resolve_catalog(connection, Catalog(name="ego"))
    assert resolved.catalog_id == 21
    assert resolved.location == "s3://bucket/ego"
    sql, params = connection.queries[0]
    assert "__hyleon_database_list()" in sql
    assert params == ["ego"]


def test_resolve_catalog_falls_back_to_the_given_location():
    connection = _registry_connection([])
    given = Catalog(name="ego", location="s3://bucket/ego")
    assert Connection._resolve_catalog(connection, given) is given


def test_resolve_catalog_rejects_an_unknown_catalog_without_location():
    connection = _registry_connection([])
    with pytest.raises(ConfigurationError, match="metadata store"):
        Connection._resolve_catalog(connection, Catalog(name="ego"))
