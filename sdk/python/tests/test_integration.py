"""Integration checks against a real Hyleon deployment.

Enabled by the [python_sdk_integration] section in test-config.toml at the
repository root.
"""

from pathlib import Path
import tomllib

import pytest

import hyleon


def _load_integration_settings():
    config = Path(__file__).resolve().parents[3] / "test-config.toml"
    if not config.is_file():
        return None
    try:
        data = tomllib.loads(config.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    section = data.get("python_sdk_integration") or {}
    if not section.get("enabled") or not section.get("metadata_dsn"):
        return None
    return section


_INTEGRATION = _load_integration_settings()

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        _INTEGRATION is None,
        reason="configure [python_sdk_integration] in test-config.toml to run integration checks",
    ),
]


def test_metadata_catalog_is_visible(library_path):
    settings = _INTEGRATION
    catalog = settings.get("catalog")
    catalogs = [{"name": catalog}] if catalog else None
    connection = hyleon.connect(
        metadata_dsn=settings["metadata_dsn"],
        catalogs=catalogs,
        role=settings.get("role", "hyleon"),
        password=settings.get("password"),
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
        statement = settings.get("sql")
        if statement:
            result = connection.sql(statement)
            assert result.num_rows >= 0
    finally:
        connection.close()
