"""Streaming query results as Arrow record batches."""

import gc

import pytest

import hyleon


def test_abandoned_stream_releases_its_prepared_statement(local_connection, prepared_api):
    native = local_connection._native
    destroy = native._functions["hyleon_prepared_destroy"]
    destroyed = []
    native._functions["hyleon_prepared_destroy"] = lambda statement: (
        destroyed.append(statement.value),
        destroy(statement),
    )
    try:
        for _ in range(5):
            cursor = native.stream_prepared("SELECT ?::INT AS value", [1])
            assert cursor.next_batch() is not None
            del cursor
            gc.collect()
    finally:
        native._functions["hyleon_prepared_destroy"] = destroy
    assert len(destroyed) == 5


def test_stream_reads_batches_with_bounded_memory(local_connection):
    total = 0
    batches = 0
    with local_connection.fetch_record_batch("SELECT range AS value FROM range(1000000)") as reader:
        for batch in reader:
            batches += 1
            total += batch.num_rows
            assert batch.column("value").to_pylist()[0] == total - batch.num_rows
    assert total == 1_000_000
    assert batches > 1


def test_stream_binds_parameters(local_connection):
    values = []
    with local_connection.fetch_record_batch(
        "SELECT ?::INT + range AS value FROM range(10)", [5]
    ) as reader:
        for batch in reader:
            values.extend(batch.column("value").to_pylist())
    assert values == list(range(5, 15))


def test_stream_rejects_parameter_count_mismatch(local_connection):
    with pytest.raises(hyleon.InvalidInputException):
        local_connection.fetch_record_batch("SELECT ?::INT", [1, 2])


def test_stream_reports_engine_errors(local_connection):
    with pytest.raises(hyleon.CatalogException):
        local_connection.fetch_record_batch("SELECT * FROM memory.main.does_not_exist")


def test_stream_closes_after_early_exit(local_connection):
    reader = local_connection.fetch_record_batch("SELECT range AS value FROM range(100)")
    next(reader)
    reader.close()
    assert reader.closed
    with pytest.raises(StopIteration):
        next(reader)
