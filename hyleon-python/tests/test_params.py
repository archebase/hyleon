"""Positional parameter binding and placeholder validation."""

import pytest

import hyleon


def test_bind_every_supported_scalar(local_connection, prepared_api):
    table = local_connection.sql(
        "SELECT ?::BIGINT AS i, ?::DOUBLE AS d, ?::VARCHAR AS s, "
        "?::BLOB AS b, ?::BOOLEAN AS flag, ?::VARCHAR AS missing",
        [7, 1.25, "text", b"\x00\xff", True, None],
    )
    assert table.to_pylist() == [
        {
            "i": 7,
            "d": 1.25,
            "s": "text",
            "b": b"\x00\xff",
            "flag": True,
            "missing": None,
        }
    ]


def test_parameters_are_not_string_interpolated(local_connection, prepared_api):
    payload = "quote ' and double \" stay data"
    table = local_connection.sql("SELECT ?::VARCHAR AS v", [payload])
    assert table.to_pylist() == [{"v": payload}]


def test_parameter_count_mismatch_is_readable(local_connection):
    with pytest.raises(hyleon.InvalidInputException) as caught:
        local_connection.sql("SELECT ?::INTEGER AS a, ?::INTEGER AS b", [1])
    message = str(caught.value)
    assert "2 positional placeholder" in message
    assert "1 parameter" in message


def test_unsupported_parameter_type_is_rejected(local_connection):
    with pytest.raises(hyleon.InvalidInputException) as caught:
        local_connection.sql("SELECT ?::INTEGER AS a", [[1, 2]])
    assert "unsupported parameter type" in str(caught.value)


def test_question_mark_inside_literal_and_comment(local_connection, prepared_api):
    table = local_connection.sql(
        "SELECT '?' AS literal, ?::INTEGER AS value -- trailing ? is a comment\n",
        [3],
    )
    assert table.to_pylist() == [{"literal": "?", "value": 3}]


@pytest.mark.parametrize(
    "sql, expected",
    [
        ("SELECT $$?$$ AS literal, ?::INTEGER AS value", 1),
        ("SELECT $tag$?$tag$ AS literal, ?::INTEGER AS value", 1),
        ("SELECT E'\\'' AS quote, ?::INTEGER AS value", 1),
        ("SELECT N'?' AS literal, ?::INTEGER AS value", 1),
        ("SELECT X'3F' AS literal, ?::INTEGER AS value", 1),
        ("SELECT `?` AS literal, ?::INTEGER AS value", 1),
        ("SELECT /* /* */ ? */ 1 AS a, ?::INTEGER AS value", 1),
        ("SELECT mye'x' AS a, ?::INTEGER AS value", 1),
        ("SELECT $1, ?::INTEGER AS value", 1),
        ("SELECT ?::INTEGER AS a, ?::INTEGER AS b", 2),
        ("SELECT 1", 0),
    ],
)
def test_placeholder_count_follows_the_engine_tokenizer(sql, expected):
    from hyleon._params import placeholder_count

    assert placeholder_count(sql) == expected
