"""COPY across a driver: records in over the copy protocol, the same rows back out as values."""

from __future__ import annotations

from typing import TYPE_CHECKING

if TYPE_CHECKING:
    import asyncpg


async def test_copy_records_round_trip_through_a_table(connection: asyncpg.Connection) -> None:
    await connection.execute("CREATE TEMP TABLE driver_copy (id INTEGER, note VARCHAR)")
    await connection.copy_records_to_table("driver_copy", records=[(1, "first"), (2, "second")])
    rows = await connection.fetch("SELECT id, note FROM driver_copy ORDER BY id")
    assert [tuple(row) for row in rows] == [(1, "first"), (2, "second")]
