"""Role, ownership, and ACL behavior over the PostgreSQL wire protocol."""

from __future__ import annotations

import uuid
from typing import TYPE_CHECKING

import asyncpg
import pytest

from conftest import server_settings

if TYPE_CHECKING:
    from collections.abc import AsyncIterator


def _name(prefix: str) -> str:
    return f"{prefix}_{uuid.uuid4().hex[:10]}"


async def _admin(connection: asyncpg.Connection, sql: str, *args: object) -> None:
    await connection.execute(sql, *args)


async def _connect_role(role: str, password: str = "", *, scram: bool = False) -> asyncpg.Connection:
    prefix = "HYLEON_PGWIRE_SCRAM" if scram else "HYLEON_PGWIRE"
    password_variable = "HYLEON_PGWIRE_SCRAM_PASSWORD" if scram else None
    settings = server_settings(prefix, password_variable)
    if settings is None:
        pytest.skip("driver tests need a running Hyleon instance")
    settings = dict(settings)
    settings["user"] = role
    if scram:
        settings["password"] = password
    return await asyncpg.connect(**settings)


async def _expect_sqlstate(awaitable, sqlstate: str) -> None:
    with pytest.raises(asyncpg.PostgresError) as raised:
        await awaitable
    assert raised.value.sqlstate == sqlstate


async def _cleanup(connection: asyncpg.Connection, schema: str, roles: list[str]) -> None:
    try:
        await connection.execute(f'DROP TABLE IF EXISTS "{schema}"."events"')
    except asyncpg.PostgresError:
        pass
    try:
        await connection.execute(f'DROP SCHEMA IF EXISTS "{schema}"')
    except asyncpg.PostgresError:
        pass
    for role in roles:
        try:
            await connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_table_read_and_write_isolation(connection: asyncpg.Connection) -> None:
    schema = _name("driver_perm")
    reader = _name("driver_reader")
    writer = _name("driver_writer")
    group = _name("driver_group")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
    await connection.execute(f'INSERT INTO "{schema}"."events" VALUES (1)')
    await connection.execute(f'CREATE ROLE "{reader}" WITH LOGIN PASSWORD \'reader-pw\'')
    await connection.execute(f'CREATE ROLE "{writer}" WITH LOGIN PASSWORD \'writer-pw\'')
    await connection.execute(f'CREATE ROLE "{group}"')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{reader}"')
    await connection.execute(f'GRANT SELECT ON TABLE "{schema}"."events" TO "{reader}"')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{group}"')
    await connection.execute(f'GRANT INSERT ON TABLE "{schema}"."events" TO "{group}"')
    await connection.execute(f'GRANT "{group}" TO "{writer}"')
    client = await _connect_role(reader)
    try:
        assert await client.fetchval(f'SELECT count(*) FROM "{schema}"."events"') == 1
        await _expect_sqlstate(
            client.execute(f'INSERT INTO "{schema}"."events" VALUES (2)'), "42501"
        )
        await _expect_sqlstate(client.execute(f'CREATE ROLE "{_name("driver_denied")}"'), "42501")
    finally:
        await client.close()
    writer_client = await _connect_role(writer)
    try:
        await writer_client.execute(f'INSERT INTO "{schema}"."events" VALUES (2)')
        await _expect_sqlstate(
            writer_client.execute(f'SELECT count(*) FROM "{schema}"."events"'), "42501"
        )
    finally:
        await writer_client.close()
    await _cleanup(connection, schema, [reader, writer, group])


async def test_prepared_select_is_rechecked_after_revoke(connection: asyncpg.Connection) -> None:
    schema = _name("driver_prepare")
    role = _name("driver_prepared")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
    await connection.execute(f'CREATE ROLE "{role}" WITH LOGIN PASSWORD \'prepared-pw\'')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
    await connection.execute(f'GRANT SELECT ON TABLE "{schema}"."events" TO "{role}"')
    client = await _connect_role(role)
    try:
        statement = await client.prepare(f'SELECT count(*) FROM "{schema}"."events"')
        assert await statement.fetchval() == 0
        await connection.execute(f'REVOKE SELECT ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(statement.fetchval(), "42501")
    finally:
        await client.close()
    await _cleanup(connection, schema, [role])


async def test_owner_can_grant_and_drop_role_reports_dependencies(connection: asyncpg.Connection) -> None:
    schema = _name("driver_owner")
    owner = _name("driver_owner_role")
    bob = _name("driver_bob")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE ROLE "{owner}" WITH LOGIN PASSWORD \'owner-pw\'')
    await connection.execute(f'CREATE ROLE "{bob}" WITH LOGIN PASSWORD \'bob-pw\'')
    await connection.execute(f'GRANT USAGE, CREATE ON SCHEMA "{schema}" TO "{owner}"')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{bob}"')
    owner_client = await _connect_role(owner)
    try:
        await owner_client.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
        await owner_client.execute(f'INSERT INTO "{schema}"."events" VALUES (1)')
        await owner_client.execute(f'GRANT SELECT ON TABLE "{schema}"."events" TO "{bob}"')
        bob_client = await _connect_role(bob)
        try:
            assert await bob_client.fetchval(f'SELECT count(*) FROM "{schema}"."events"') == 1
            await _expect_sqlstate(
                bob_client.execute(f'GRANT INSERT ON TABLE "{schema}"."events" TO "{owner}"'),
                "42501",
            )
        finally:
            await bob_client.close()
        await _expect_sqlstate(
            connection.execute(f'DROP ROLE "{owner}"'), "2BP01"
        )
        await owner_client.execute(f'ALTER TABLE "{schema}"."events" OWNER TO "{bob}"')
    finally:
        await owner_client.close()
    await _cleanup(connection, schema, [owner, bob])


async def test_a_nologin_role_cannot_connect(connection: asyncpg.Connection) -> None:
    role = _name("driver_nologin")
    await connection.execute(f'CREATE ROLE "{role}"')
    try:
        await _expect_sqlstate(_connect_role(role), "28000")
    finally:
        await _cleanup(connection, _name("unused"), [role])


async def test_scram_role_login_and_revoke_role_membership(scram_connection: asyncpg.Connection) -> None:
    schema = _name("driver_scram_acl")
    member = _name("driver_member")
    group = _name("driver_group")
    password = "scram-member-pw"
    await scram_connection.execute(f'CREATE SCHEMA "{schema}"')
    await scram_connection.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
    await scram_connection.execute(f'CREATE ROLE "{member}" WITH LOGIN PASSWORD \'{password}\'')
    await scram_connection.execute(f'CREATE ROLE "{group}"')
    await scram_connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{group}"')
    await scram_connection.execute(f'GRANT SELECT ON TABLE "{schema}"."events" TO "{group}"')
    await scram_connection.execute(f'GRANT "{group}" TO "{member}"')
    client = await _connect_role(member, password, scram=True)
    try:
        assert await client.fetchval(f'SELECT count(*) FROM "{schema}"."events"') == 0
        await scram_connection.execute(f'REVOKE "{group}" FROM "{member}"')
        await _expect_sqlstate(
            client.fetchval(f'SELECT count(*) FROM "{schema}"."events"'), "42501"
        )
    finally:
        await client.close()
    await _cleanup(scram_connection, schema, [member, group])
