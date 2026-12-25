"""Settings that arrive over a session rather than a deployment file."""

from __future__ import annotations

import asyncpg
import pytest


async def test_an_unknown_setting_is_refused(connection: asyncpg.Connection) -> None:
    with pytest.raises(asyncpg.UndefinedObjectError) as raised:
        await connection.execute("SELECT set_config('driver_no_such_setting', 'x', false)")
    assert raised.value.sqlstate == "42704"
