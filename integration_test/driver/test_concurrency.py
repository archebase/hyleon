from __future__ import annotations

import asyncio
import uuid

import asyncpg
import pytest

from conftest import server_settings


def _name(prefix: str) -> str:
    return f"{prefix}_{uuid.uuid4().hex[:10]}"


async def _connect_admin() -> asyncpg.Connection:
    settings = server_settings("HYLEON_PGWIRE")
    if settings is None:
        pytest.skip("driver tests need a running Hyleon instance")
    return await asyncpg.connect(**settings)


async def _connect_role(role: str, password: str = "") -> asyncpg.Connection:
    settings = server_settings("HYLEON_PGWIRE")
    if settings is None:
        pytest.skip("driver tests need a running Hyleon instance")
    settings = dict(settings)
    settings["user"] = role
    if password:
        settings["password"] = password
    return await asyncpg.connect(**settings)


async def _connect_scram_role(role: str, password: str) -> asyncpg.Connection:
    settings = server_settings("HYLEON_PGWIRE_SCRAM", "HYLEON_PGWIRE_SCRAM_PASSWORD")
    if settings is None:
        pytest.skip("scram driver tests need a running Hyleon instance")
    settings = dict(settings)
    settings["user"] = role
    settings["password"] = password
    return await asyncpg.connect(**settings)


async def _expect_sqlstate(awaitable, sqlstate: str) -> None:
    with pytest.raises(asyncpg.PostgresError) as raised:
        await awaitable
    assert raised.value.sqlstate == sqlstate


async def _cleanup(connection: asyncpg.Connection, schema: str, roles: list[str]) -> None:
    try:
        await connection.execute(f'DROP TABLE IF EXISTS "{schema}"."items"')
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


async def test_concurrent_role_creation_has_one_winner(connection: asyncpg.Connection) -> None:
    role = _name("concurrent_create")
    first = await _connect_admin()
    second = await _connect_admin()
    try:
        results = await asyncio.gather(
            first.execute(f'CREATE ROLE "{role}"'),
            second.execute(f'CREATE ROLE "{role}"'),
            return_exceptions=True,
        )
        errors = [result for result in results if isinstance(result, BaseException)]
        assert len(errors) == 1
        assert isinstance(errors[0], asyncpg.PostgresError)
        assert errors[0].sqlstate == "42710"
        assert await connection.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 1
    finally:
        await first.close()
        await second.close()
        try:
            await connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_concurrent_role_rename_has_one_winner(connection: asyncpg.Connection) -> None:
    source = _name("concurrent_rename")
    first_target = _name("rename_a")
    second_target = _name("rename_b")
    await connection.execute(f'CREATE ROLE "{source}"')
    first = await _connect_admin()
    second = await _connect_admin()
    try:
        results = await asyncio.gather(
            first.execute(f'ALTER ROLE "{source}" RENAME TO "{first_target}"'),
            second.execute(f'ALTER ROLE "{source}" RENAME TO "{second_target}"'),
            return_exceptions=True,
        )
        errors = [result for result in results if isinstance(result, BaseException)]
        assert len(errors) == 1
        assert isinstance(errors[0], asyncpg.PostgresError)
        assert errors[0].sqlstate == "42704"
        names = await connection.fetch(
            "SELECT rolname FROM pg_catalog.pg_roles "
            "WHERE rolname IN ($1, $2, $3)",
            source,
            first_target,
            second_target,
        )
        surviving = [row["rolname"] for row in names]
        assert len(surviving) == 1
        assert surviving[0] in {first_target, second_target}
    finally:
        await first.close()
        await second.close()
        for role in [source, first_target, second_target]:
            try:
                await connection.execute(f'DROP ROLE "{role}"')
            except asyncpg.PostgresError:
                pass


async def test_active_session_sees_disable_enable_and_drop(connection: asyncpg.Connection) -> None:
    role = _name("active_session")
    await connection.execute(f'CREATE ROLE "{role}" WITH LOGIN PASSWORD \'active-pw\'')
    client = await _connect_role(role, "active-pw")
    try:
        assert await client.fetchval("SELECT 1") == 1
        await connection.execute(f'ALTER ROLE "{role}" NOLOGIN')
        await _expect_sqlstate(client.fetchval("SELECT 1"), "42501")
        await _expect_sqlstate(_connect_role(role, "active-pw"), "28000")
        await connection.execute(f'ALTER ROLE "{role}" LOGIN')
        assert await client.fetchval("SELECT 1") == 1
        await connection.execute(f'DROP ROLE "{role}"')
        await _expect_sqlstate(client.fetchval("SELECT 1"), "42501")
        await _expect_sqlstate(_connect_role(role, "active-pw"), "28000")
    finally:
        await client.close()
        try:
            await connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_role_ddl_transaction_commits_and_rolls_back(
    connection: asyncpg.Connection,
) -> None:
    committed = _name("tx_commit")
    rolled_back = _name("tx_rollback")
    try:
        async with connection.transaction():
            await connection.execute(f'CREATE ROLE "{committed}"')
            assert await connection.fetchval(
                "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", committed
            ) == 1
        assert await connection.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", committed
        ) == 1
        transaction = connection.transaction()
        await transaction.start()
        await connection.execute(f'CREATE ROLE "{rolled_back}"')
        assert await connection.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", rolled_back
        ) == 1
        await transaction.rollback()
        assert await connection.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", rolled_back
        ) == 0
    finally:
        for role in [committed, rolled_back]:
            try:
                await connection.execute(f'DROP ROLE "{role}"')
            except asyncpg.PostgresError:
                pass


async def test_role_ddl_transaction_failure_aborts_and_rolls_back(
    connection: asyncpg.Connection,
) -> None:
    role = _name("tx_fail")
    transaction = connection.transaction()
    await transaction.start()
    try:
        await connection.execute(f'CREATE ROLE "{role}"')
        with pytest.raises(asyncpg.PostgresError) as raised:
            await connection.execute(f'CREATE ROLE "{role}"')
        assert raised.value.sqlstate == "42710"
        await _expect_sqlstate(connection.fetchval("SELECT 1"), "25P02")
        await transaction.rollback()
        assert await connection.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 0
    finally:
        try:
            await connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_uncommitted_role_change_is_invisible_to_another_session(
    connection: asyncpg.Connection,
) -> None:
    role = _name("tx_isolated")
    first = await _connect_admin()
    second = await _connect_admin()
    try:
        transaction = first.transaction()
        await transaction.start()
        await first.execute(f'CREATE ROLE "{role}"')
        assert await first.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 1
        assert await second.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 0
        await transaction.commit()
        assert await second.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 1

        transaction = first.transaction()
        await transaction.start()
        await first.execute(f'DROP ROLE "{role}"')
        assert await first.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 0
        assert await second.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 1
        await transaction.rollback()
        assert await first.fetchval(
            "SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = $1", role
        ) == 1
    finally:
        await first.close()
        await second.close()
        try:
            await connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_role_password_change_transaction_isolation(
    scram_connection: asyncpg.Connection,
) -> None:
    role = _name("tx_password")
    await scram_connection.execute(f"CREATE ROLE \"{role}\" WITH LOGIN PASSWORD 'old-pw'")
    try:
        transaction = scram_connection.transaction()
        await transaction.start()
        await scram_connection.execute(f"ALTER ROLE \"{role}\" PASSWORD 'rolled-pw'")
        await _expect_sqlstate(_connect_scram_role(role, "rolled-pw"), "28P01")
        old_client = await _connect_scram_role(role, "old-pw")
        await old_client.close()
        await transaction.rollback()
        await _expect_sqlstate(_connect_scram_role(role, "rolled-pw"), "28P01")
        old_client = await _connect_scram_role(role, "old-pw")
        await old_client.close()

        transaction = scram_connection.transaction()
        await transaction.start()
        await scram_connection.execute(f"ALTER ROLE \"{role}\" PASSWORD 'new-pw'")
        await _expect_sqlstate(_connect_scram_role(role, "new-pw"), "28P01")
        old_client = await _connect_scram_role(role, "old-pw")
        await old_client.close()
        await transaction.commit()
        await _expect_sqlstate(_connect_scram_role(role, "old-pw"), "28P01")
        new_client = await _connect_scram_role(role, "new-pw")
        await new_client.close()
    finally:
        try:
            await scram_connection.execute(f'DROP ROLE "{role}"')
        except asyncpg.PostgresError:
            pass


async def test_prepared_statement_sees_cross_session_acl_changes(
    connection: asyncpg.Connection,
) -> None:
    schema = _name("concurrent_prepare")
    role = _name("concurrent_prepared")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE TABLE "{schema}"."items" (id BIGINT)')
    await connection.execute(f'INSERT INTO "{schema}"."items" VALUES (1), (2)')
    await connection.execute(f'CREATE ROLE "{role}" WITH LOGIN PASSWORD \'prepared-pw\'')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
    await connection.execute(f'GRANT SELECT ON TABLE "{schema}"."items" TO "{role}"')
    client = await _connect_role(role, "prepared-pw")
    try:
        statement = await client.prepare(f'SELECT count(*) FROM "{schema}"."items"')
        assert await statement.fetchval() == 2
        await connection.execute(
            f'REVOKE SELECT ON TABLE "{schema}"."items" FROM "{role}"'
        )
        await _expect_sqlstate(statement.fetchval(), "42501")
        await connection.execute(
            f'GRANT SELECT ON TABLE "{schema}"."items" TO "{role}"'
        )
        assert await statement.fetchval() == 2
        await connection.execute(f'REVOKE USAGE ON SCHEMA "{schema}" FROM "{role}"')
        await _expect_sqlstate(statement.fetchval(), "42501")
        await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
        assert await statement.fetchval() == 2
        await connection.execute(f'ALTER ROLE "{role}" NOLOGIN')
        await _expect_sqlstate(statement.fetchval(), "42501")
        await connection.execute(f'ALTER ROLE "{role}" LOGIN')
        assert await statement.fetchval() == 2
    finally:
        await client.close()
        await _cleanup(connection, schema, [role])


async def test_concurrent_revoke_and_prepared_execution_is_consistent(
    connection: asyncpg.Connection,
) -> None:
    schema = _name("concurrent_race")
    role = _name("concurrent_race_role")
    await connection.execute(f'CREATE SCHEMA "{schema}"')
    await connection.execute(f'CREATE TABLE "{schema}"."items" (id BIGINT)')
    await connection.execute(f'INSERT INTO "{schema}"."items" VALUES (1), (2)')
    await connection.execute(f'CREATE ROLE "{role}" WITH LOGIN PASSWORD \'race-pw\'')
    await connection.execute(f'GRANT USAGE ON SCHEMA "{schema}" TO "{role}"')
    await connection.execute(f'GRANT SELECT ON TABLE "{schema}"."items" TO "{role}"')
    client = await _connect_role(role, "race-pw")
    try:
        statement = await client.prepare(f'SELECT count(*) FROM "{schema}"."items"')
        for _ in range(5):
            results = await asyncio.gather(
                connection.execute(
                    f'REVOKE SELECT ON TABLE "{schema}"."items" FROM "{role}"'
                ),
                statement.fetchval(),
                return_exceptions=True,
            )
            assert not isinstance(results[0], BaseException)
            if isinstance(results[1], BaseException):
                assert isinstance(results[1], asyncpg.PostgresError)
                assert results[1].sqlstate == "42501"
            else:
                assert results[1] == 2
            await _expect_sqlstate(statement.fetchval(), "42501")
            await connection.execute(
                f'GRANT SELECT ON TABLE "{schema}"."items" TO "{role}"'
            )
            assert await statement.fetchval() == 2
    finally:
        await client.close()
        await _cleanup(connection, schema, [role])
