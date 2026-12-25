"""Optional numpy and pandas conversions."""

import pytest


def test_fetch_numpy_returns_columns(local_connection):
    columns = local_connection.fetch_numpy(
        "SELECT range AS value, range * 2 AS doubled FROM range(5)"
    )
    assert set(columns) == {"value", "doubled"}
    assert columns["value"].tolist() == [0, 1, 2, 3, 4]
    assert columns["doubled"].tolist() == [0, 2, 4, 6, 8]


def test_fetch_pandas_returns_dataframe(local_connection):
    pytest.importorskip("pandas")
    frame = local_connection.fetch_pandas("SELECT range AS value FROM range(3)")
    assert list(frame.columns) == ["value"]
    assert frame["value"].tolist() == [0, 1, 2]
