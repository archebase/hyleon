"""Metadata-registry catalogs: attach statements resolve registry rows by name."""

from types import SimpleNamespace

from hyleon._config import Catalog, ObjectStorageSettings
from hyleon._connection import Connection, _attach_statement


def test_attach_statement_carries_the_registry_id():
    statement = _attach_statement(Catalog(name="ego", location="s3://bucket/ego", catalog_id=21))
    assert "HYLEON_CATALOG_ID 21" in statement
    assert "LANCE_READ_ONLY true" in statement
    assert "s3://bucket/ego" in statement


def test_attach_statement_without_id_keeps_the_path_form():
    statement = _attach_statement(Catalog(name="ego", location="s3://bucket/ego"))
    assert "HYLEON_CATALOG_ID" not in statement
    assert "HYLEON_CATALOG_NAME" not in statement
    assert "TYPE LANCE" in statement


def test_attach_statement_resolves_the_registry_by_name():
    statement = _attach_statement(Catalog(name="ego"), resolve_catalog_name=True)
    assert "HYLEON_CATALOG_NAME 'ego'" in statement
    assert "HYLEON_CATALOG_ID" not in statement
    assert "ATTACH IF NOT EXISTS '' AS \"ego\"" in statement
    assert "LANCE_READ_ONLY true" in statement


def test_setup_attaches_registry_catalog_by_name():
    connection = object.__new__(Connection)
    connection._config = SimpleNamespace(
        metadata_backend="postgres",
        metadata_dsn="postgresql://db",
        metadata_path=None,
        settings={},
        grammar_extensions=(),
        catalogs=(Catalog(name="ego"),),
        object_storage=ObjectStorageSettings(),
    )
    statements = []
    connection._run_setup = statements.append
    connection._authenticate = lambda: None
    connection._setup()
    assert any("HYLEON_CATALOG_NAME 'ego'" in statement for statement in statements)
