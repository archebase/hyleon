"""The extended protocol as a driver uses it: typed parameters in, typed values out.

asyncpg picks the binary formats and the parameter types itself, so a value that survives a round
trip here is one the server encoded the way a PostgreSQL client expects to read it.
"""

from __future__ import annotations

import datetime
import decimal
import uuid
from typing import TYPE_CHECKING

import pytest

if TYPE_CHECKING:
    import asyncpg


async def test_parameters_arrive_with_their_types(connection: asyncpg.Connection) -> None:
    row = await connection.fetchrow(
        "SELECT $1::int AS i, $2::text AS t, $3::numeric AS n, $4::boolean AS b",
        41,
        "answer",
        decimal.Decimal("1.25"),
        True,
    )
    assert row == (41, "answer", decimal.Decimal("1.25"), True)


async def test_a_prepared_statement_is_reused(connection: asyncpg.Connection) -> None:
    statement = await connection.prepare("SELECT $1::int * 2 AS doubled")
    assert await statement.fetchval(21) == 42
    assert await statement.fetchval(2) == 4


async def test_null_survives_both_directions(connection: asyncpg.Connection) -> None:
    row = await connection.fetchrow("SELECT $1::int AS passed, NULL::text AS made", None)
    assert row == (None, None)


async def test_result_types_a_client_maps(connection: asyncpg.Connection) -> None:
    row = await connection.fetchrow(
        """
        SELECT 1::bigint AS big, 2.5::double precision AS real_number,
               DATE '2024-02-29' AS day, TIMESTAMP '2024-02-29 12:34:56' AS moment,
               '6f1b7b1e-1c0e-4b6a-9b3f-3f9f0f9b1e1c'::uuid AS identifier
        """
    )
    assert row["big"] == 1
    assert row["real_number"] == 2.5
    assert row["day"] == datetime.date(2024, 2, 29)
    assert row["moment"] == datetime.datetime(2024, 2, 29, 12, 34, 56)
    assert row["identifier"] == uuid.UUID("6f1b7b1e-1c0e-4b6a-9b3f-3f9f0f9b1e1c")


async def test_a_command_tag_is_reported(connection: asyncpg.Connection) -> None:
    await connection.execute("CREATE TEMP TABLE driver_tag (id INTEGER)")
    tag = await connection.execute("INSERT INTO driver_tag VALUES (1), (2)")
    assert tag == "INSERT 0 2"


async def test_a_transaction_rolls_back(connection: asyncpg.Connection) -> None:
    await connection.execute("CREATE TEMP TABLE driver_rollback (id INTEGER)")

    with pytest.raises(RuntimeError):
        async with connection.transaction():
            await connection.execute("INSERT INTO driver_rollback VALUES (1)")
            raise RuntimeError("abandon the transaction")

    assert await connection.fetchval("SELECT count(*) FROM driver_rollback") == 0


async def test_a_command_tag_of_a_skipped_creation_reports_the_rows(
    connection: asyncpg.Connection,
) -> None:
    await connection.execute("CREATE TEMP TABLE driver_skipped_ctas (id INTEGER)")
    await connection.execute("INSERT INTO driver_skipped_ctas VALUES (1), (2)")

    notices: list[str] = []
    connection.add_log_listener(lambda connection, message: notices.append(message))
    tag = await connection.execute(
        "CREATE TEMP TABLE IF NOT EXISTS driver_skipped_ctas AS SELECT id FROM driver_skipped_ctas"
    )

    assert tag == "SELECT 0"
    assert any("already exists, skipping" in str(notice) for notice in notices)
    assert await connection.fetchval("SELECT count(*) FROM driver_skipped_ctas") == 2


async def test_a_command_tag_of_a_dropped_table_names_the_table(
    connection: asyncpg.Connection,
) -> None:
    await connection.execute("DROP TABLE IF EXISTS driver_dropped_absent")
    tag = await connection.execute("DROP TABLE IF EXISTS driver_dropped_absent")
    assert tag == "DROP TABLE"


async def test_a_command_tag_of_a_transaction_control_is_the_postgresql_word(
    connection: asyncpg.Connection,
) -> None:
    assert await connection.execute("BEGIN") == "BEGIN"
    assert await connection.execute("START TRANSACTION") == "BEGIN"
    assert await connection.execute("END") == "COMMIT"
    assert await connection.execute("BEGIN") == "BEGIN"
    assert await connection.execute("ABORT") == "ROLLBACK"


async def test_an_empty_prepared_statement_produces_no_rows(
    connection: asyncpg.Connection,
) -> None:
    statement = await connection.prepare("")
    assert await statement.fetch() == []
    assert await connection.fetch("") == []
