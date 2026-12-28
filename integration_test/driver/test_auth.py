"""Password authentication, which is a deployment setting rather than a session one.

The server under test trusts its clients; the instance the runner starts for this file asks for
SCRAM-SHA-256, so a connection that succeeds proves the handshake.
"""

from __future__ import annotations

import uuid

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


async def test_an_unknown_role_is_refused_on_the_trusted_instance() -> None:
    settings = server_settings("HYLEON_PGWIRE")
    if settings is None:
        pytest.skip("driver tests need a running Hyleon instance")
    settings = dict(settings)
    settings["user"] = "driver_no_such_role"
    with pytest.raises(asyncpg.InvalidAuthorizationSpecificationError) as raised:
        await asyncpg.connect(**settings)
    assert raised.value.sqlstate == "28000"


async def test_a_scram_role_without_a_verifier_is_refused(
    scram_connection: asyncpg.Connection,
) -> None:
    role = f"driver_no_verifier_{uuid.uuid4().hex[:10]}"
    await scram_connection.execute(f'CREATE ROLE "{role}" WITH LOGIN')
    try:
        settings = server_settings("HYLEON_PGWIRE_SCRAM", "HYLEON_PGWIRE_SCRAM_PASSWORD")
        assert settings is not None
        settings = dict(settings)
        settings["user"] = role
        settings["password"] = "any-password"
        with pytest.raises(asyncpg.InvalidPasswordError) as raised:
            await asyncpg.connect(**settings)
        assert raised.value.sqlstate == "28P01"
    finally:
        await scram_connection.execute(f'DROP ROLE "{role}"')
