"""The server a driver test connects to, taken from the same variables the corpus runner uses."""

from __future__ import annotations

import os
from collections.abc import AsyncIterator, Callable

import asyncpg
import pytest


def server_settings(prefix: str = "HYLEON_PGWIRE", password_variable: str | None = None) -> dict[str, object] | None:
    """Connection settings for the server under test, or None when it was not configured."""
    address = os.environ.get(f"{prefix}_ADDR", "")
    if not address:
        return None
    host, _, port = address.rpartition(":")
    settings: dict[str, object] = {
        "host": host,
        "port": int(port),
        "user": os.environ.get(f"{prefix}_USER", "hyleon"),
        "database": os.environ.get(f"{prefix}_DATABASE", "hyleon"),
    }
    if password_variable is not None:
        settings["password"] = os.environ.get(password_variable, "")
    return settings


def connection_fixture(
    prefix: str, password_variable: str | None, hint: str
) -> Callable[[], AsyncIterator[asyncpg.Connection]]:
    async def connect() -> AsyncIterator[asyncpg.Connection]:
        settings = server_settings(prefix, password_variable)
        if settings is None:
            pytest.skip(hint)
        client = await asyncpg.connect(**settings)
        try:
            yield client
        finally:
            await client.close()

    return connect


connection = pytest.fixture(
    connection_fixture(
        "HYLEON_PGWIRE",
        None,
        "set HYLEON_PGWIRE_ADDR to run the driver tests against a server",
    )
)

scram_connection = pytest.fixture(
    connection_fixture(
        "HYLEON_PGWIRE_SCRAM",
        "HYLEON_PGWIRE_SCRAM_PASSWORD",
        "set HYLEON_PGWIRE_SCRAM_ADDR to run the authentication tests",
    )
)
