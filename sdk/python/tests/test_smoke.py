"""Minimal public API: connect, sql, execute, close."""

import datetime

import pyarrow as pa
import pytest

import hyleon


def test_select_one_returns_arrow_table(local_connection):
    assert "hyleon" in local_connection.engine_version.lower()
    table = local_connection.sql("SELECT 1 AS answer")
    assert isinstance(table, pa.Table)
    assert table.schema.names == ["answer"]
    assert table.column("answer").type == pa.int32()
    assert table.to_pylist() == [{"answer": 1}]


def test_result_larger_than_one_chunk(local_connection):
    table = local_connection.sql("SELECT * FROM range(10000) t(i) WHERE i % 3 = 0")
    assert table.num_rows == 3334
    assert table.column("i").type == pa.int64()
    assert table.to_pylist()[0] == {"i": 0}
    assert table.to_pylist()[-1] == {"i": 9999}


def test_null_blob_and_timestamp_types(local_connection):
    table = local_connection.sql(
        "SELECT NULL::INTEGER AS n, 'abc'::BLOB AS payload, TIMESTAMP '2026-11-29 10:00:00' AS ts"
    )
    row = table.to_pylist()[0]
    assert row["n"] is None
    assert row["payload"] == b"abc"
    assert row["ts"] == datetime.datetime(2026, 11, 29, 10, 0)
    assert table.schema.field("ts").type == pa.timestamp("us")


def test_execute_alias_and_ddl_empty_table(local_connection):
    result = local_connection.execute("CREATE TABLE memory.main.scratch (a INTEGER)")
    assert isinstance(result, pa.Table)
    assert result.num_rows == 0
    local_connection.execute("INSERT INTO memory.main.scratch VALUES (7)")
    assert local_connection.sql("SELECT a FROM memory.main.scratch").to_pylist() == [{"a": 7}]


def test_connection_closes_and_context_manager(tmp_path, library_path):
    with hyleon.connect(
        metadata_path=str(tmp_path / "meta.duckdb"),
        temp_directory=str(tmp_path / "tmp"),
        threads=1,
        role="hyleon",
        password="hyleon-local-password",
        library_path=library_path,
    ) as connection:
        assert connection.sql("SELECT 1").num_rows == 1
    assert connection.closed
    with pytest.raises(hyleon.HyleonError):
        connection.sql("SELECT 1")


def test_zero_row_query_preserves_schema(local_connection):
    table = local_connection.sql("SELECT 1 AS answer WHERE FALSE")
    assert table.num_rows == 0
    assert table.schema.names == ["answer"]
    reader = local_connection.fetch_record_batch("SELECT 1 AS answer WHERE FALSE")
    streamed = reader.read_all()
    assert streamed.num_rows == 0
    assert streamed.schema.names == ["answer"]
