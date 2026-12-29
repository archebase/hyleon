"""Integration checks against a real Hyleon deployment.

Skipped unless HYLEON_INTEGRATION=1 and HYLEON_METADATA_DSN are set.
Set HYLEON_INTEGRATION_CATALOG to check a catalog resolved from the metadata store.
"""

import os

import pytest

import hyleon

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        os.environ.get("HYLEON_INTEGRATION") != "1",
        reason="set HYLEON_INTEGRATION=1 to run integration checks",
    ),
    pytest.mark.skipif(
        not os.environ.get("HYLEON_METADATA_DSN"),
        reason="set HYLEON_METADATA_DSN to reach the PostgreSQL metadata store",
    ),
]


def test_metadata_catalog_is_visible(library_path):
    catalog = os.environ.get("HYLEON_INTEGRATION_CATALOG")
    catalogs = [{"name": catalog}] if catalog else None
    connection = hyleon.connect(
        metadata_dsn=os.environ["HYLEON_METADATA_DSN"],
        catalogs=catalogs,
        role=os.environ.get("HYLEON_INTEGRATION_ROLE", "hyleon"),
        password=os.environ.get("HYLEON_INTEGRATION_PASSWORD"),
        library_path=library_path,
    )
    try:
        if catalog:
            tables = connection.sql(
                "SELECT table_schema, table_name FROM information_schema.tables "
                f"WHERE table_catalog = '{catalog}' LIMIT 50"
            )
            assert tables.num_rows > 0
        else:
            assert connection.sql("SELECT 1 AS ok").to_pylist() == [{"ok": 1}]
        statement = os.environ.get("HYLEON_INTEGRATION_SQL")
        if statement:
            result = connection.sql(statement)
            assert result.num_rows >= 0
    finally:
        connection.close()
