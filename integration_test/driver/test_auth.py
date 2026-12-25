"""Password authentication, which is a deployment setting rather than a session one.

The server under test trusts its clients; the instance the runner starts for this file asks for
SCRAM-SHA-256, so a connection that succeeds proves the handshake.
"""

from __future__ import annotations

import asyncpg
import pytest

from conftest import server_settings


async def test_scram_sha_256_is_accepted(scram_connection: asyncpg.Connection) -> None:
    assert await scram_connection.fetchval("SELECT 1") == 1


async def test_a_wrong_password_is_refused() -> None:
    settings = server_settings("HYLEON_PGWIRE_SCRAM", "HYLEON_PGWIRE_SCRAM_PASSWORD")
    if settings is None:
        pytest.skip("set HYLEON_PGWIRE_SCRAM_ADDR to run the authentication tests")
    settings["password"] = "not-the-password"
    with pytest.raises(asyncpg.InvalidPasswordError) as raised:
        await asyncpg.connect(**settings)
    assert raised.value.sqlstate == "28P01"


async def test_an_unknown_role_is_refused() -> None:
    settings = server_settings("HYLEON_PGWIRE_SCRAM", "HYLEON_PGWIRE_SCRAM_PASSWORD")
    if settings is None:
        pytest.skip("set HYLEON_PGWIRE_SCRAM_ADDR to run the authentication tests")
    settings["user"] = "driver_no_such_role"
    with pytest.raises(asyncpg.InvalidAuthorizationSpecificationError) as raised:
        await asyncpg.connect(**settings)
    assert raised.value.sqlstate == "28000"
