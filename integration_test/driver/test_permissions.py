"""Role, ownership, and ACL behavior over the PostgreSQL wire protocol."""

from __future__ import annotations

import contextlib
import uuid

import asyncpg
import pytest

from conftest import server_settings


def _name(prefix: str) -> str:
    return f"{prefix}_{uuid.uuid4().hex[:10]}"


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
    with contextlib.suppress(asyncpg.PostgresError):
        await connection.execute(f'DROP TABLE IF EXISTS "{schema}"."events"')
    with contextlib.suppress(asyncpg.PostgresError):
        await connection.execute(f'DROP SCHEMA IF EXISTS "{schema}"')
    for role in roles:
        with contextlib.suppress(asyncpg.PostgresError):
            await connection.execute(f'DROP ROLE "{role}"')


async def test_prepared_statements_are_rechecked_after_revoke(
    connection: asyncpg.Connection,
) -> None:
    schema = _name("driver_prepare")
    role = _name("driver_prepared")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
    await connection.execute(f'INSERT INTO "{schema}"."events" VALUES (1), (2)')
    await connection.execute(f"CREATE ROLE \"{role}\" WITH LOGIN PASSWORD 'prepared-pw'")
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
    await connection.execute(f'GRANT SELECT, INSERT, UPDATE, DELETE, TRUNCATE ON TABLE "{schema}"."events" TO "{role}"')
    client = await _connect_role(role)
    try:
        select_statement = await client.prepare(f'SELECT count(*) FROM "{schema}"."events"')
        insert_statement = await client.prepare(f'INSERT INTO "{schema}"."events" VALUES ($1)')
        update_statement = await client.prepare(f'UPDATE "{schema}"."events" SET id = id WHERE id = $1')
        delete_statement = await client.prepare(f'DELETE FROM "{schema}"."events" WHERE id = $1')
        truncate_statement = await client.prepare(f'TRUNCATE TABLE "{schema}"."events"')
        assert await select_statement.fetchval() == 2
        await connection.execute(f'REVOKE USAGE ON SCHEMA "{schema}" FROM "{role}"')
        await _expect_sqlstate(select_statement.fetchval(), "42501")
        await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
        assert await select_statement.fetchval() == 2
        await insert_statement.fetch(3)
        await update_statement.fetch(3)
        await delete_statement.fetch(3)
        await connection.execute(f'REVOKE SELECT ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(select_statement.fetchval(), "42501")
        await connection.execute(f'REVOKE INSERT ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(insert_statement.fetch(4), "42501")
        await connection.execute(f'REVOKE UPDATE ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(update_statement.fetch(1), "42501")
        await connection.execute(f'REVOKE DELETE ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(delete_statement.fetch(2), "42501")
        await connection.execute(f'REVOKE TRUNCATE ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(truncate_statement.fetch(), "42501")
        await connection.execute(f'GRANT SELECT, INSERT, UPDATE ON TABLE "{schema}"."events" TO "{role}"')
        merge_statement = await client.prepare(
            f'MERGE INTO "{schema}"."events" USING (SELECT 1::BIGINT AS id) AS s '
            f'ON "{schema}"."events".id = s.id '
            f"WHEN MATCHED THEN UPDATE SET id = s.id "
            f"WHEN NOT MATCHED THEN INSERT (id) VALUES (s.id)"
        )
        await connection.execute(f'REVOKE UPDATE ON TABLE "{schema}"."events" FROM "{role}"')
        await _expect_sqlstate(merge_statement.fetch(), "42501")
        assert await connection.fetchval(f'SELECT count(*) FROM "{schema}"."events"') == 2
    finally:
        await client.close()
    await _cleanup(connection, schema, [role])


async def test_a_nologin_role_cannot_connect(connection: asyncpg.Connection) -> None:
    role = _name("driver_nologin")
    await connection.execute(f'CREATE ROLE "{role}"')
    try:
        await _expect_sqlstate(_connect_role(role), "28000")
    finally:
        await _cleanup(connection, _name("unused"), [role])


async def test_a_role_can_change_its_own_password(
    scram_connection: asyncpg.Connection,
) -> None:
    role = _name("driver_self_pw")
    old_password = "self-old-pw"
    new_password = "self-new-pw"
    await scram_connection.execute(f"CREATE ROLE \"{role}\" WITH LOGIN PASSWORD '{old_password}'")
    try:
        client = await _connect_role(role, old_password, scram=True)
        try:
            await client.execute(f"ALTER ROLE CURRENT_USER PASSWORD '{new_password}'")
            await _expect_sqlstate(client.execute(f'ALTER ROLE "{role}" NOLOGIN'), "42501")
            await _expect_sqlstate(client.execute(f'ALTER ROLE "{role}" SUPERUSER'), "42501")
        finally:
            await client.close()
        with pytest.raises(asyncpg.InvalidPasswordError) as raised:
            await _connect_role(role, old_password, scram=True)
        assert raised.value.sqlstate == "28P01"
        client = await _connect_role(role, new_password, scram=True)
        try:
            assert await client.fetchval("SELECT current_user") == role
        finally:
            await client.close()
    finally:
        await scram_connection.execute(f'DROP ROLE "{role}"')


async def test_scram_role_login_and_revoke_role_membership(scram_connection: asyncpg.Connection) -> None:
    schema = _name("driver_scram_acl")
    member = _name("driver_member")
    group = _name("driver_group")
    password = "scram-member-pw"
    await scram_connection.execute(f'CREATE SCHEMA "{schema}"')
    await scram_connection.execute(f'CREATE TABLE "{schema}"."events" (id BIGINT)')
    await scram_connection.execute(f"CREATE ROLE \"{member}\" WITH LOGIN PASSWORD '{password}'")
    await scram_connection.execute(f'CREATE ROLE "{group}"')
    await scram_connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{group}"')
    await scram_connection.execute(f'GRANT SELECT ON TABLE "{schema}"."events" TO "{group}"')
    await scram_connection.execute(f'GRANT "{group}" TO "{member}"')
    client = await _connect_role(member, password, scram=True)
    try:
        assert await client.fetchval(f'SELECT count(*) FROM "{schema}"."events"') == 0
        await scram_connection.execute(f'REVOKE "{group}" FROM "{member}"')
        await _expect_sqlstate(client.fetchval(f'SELECT count(*) FROM "{schema}"."events"'), "42501")
    finally:
        await client.close()
    await _cleanup(scram_connection, schema, [member, group])


async def test_startup_options_cannot_set_superuser_settings(connection: asyncpg.Connection) -> None:
    role = _name("driver_startup_option")
    await connection.execute(f'CREATE ROLE "{role}" WITH LOGIN')
    try:
        settings = server_settings("HYLEON_PGWIRE")
        assert settings is not None
        settings = dict(settings)
        settings["user"] = role
        await _expect_sqlstate(
            asyncpg.connect(
                **settings,
                server_settings={"options": "-c temp_directory=/tmp/hyleon-driver-startup-option"},
            ),
            "42501",
        )
        client = await asyncpg.connect(
            **settings,
            server_settings={"options": "-c application_name=startup_option_ok"},
        )
        try:
            assert await client.fetchval("SHOW application_name") == "startup_option_ok"
        finally:
            await client.close()
    finally:
        await connection.execute(f'DROP ROLE "{role}"')
