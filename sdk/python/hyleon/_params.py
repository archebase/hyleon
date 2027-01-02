"""Validation for positional SQL parameters."""

from __future__ import annotations

from collections.abc import Mapping, Set

from ._errors import InvalidInputException

_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1
_ESCAPE_STRING_PREFIXES = ("e", "E")
_STRING_PREFIXES = ("b", "B", "n", "N", "x", "X")
_QUOTED_DELIMITERS = ("'", '"', "`")


def validate_params(params):
    """Return params as a list of supported scalars, or raise a readable error."""
    if params is None:
        return []
    if isinstance(params, (str, bytes, bytearray, Mapping, Set)) or not hasattr(params, "__iter__"):
        raise InvalidInputException(
            f"params must be a sequence of values, not {type(params).__name__}; "
            "write sql('... ? ...', [value])"
        )
    values = list(params)
    for index, value in enumerate(values, start=1):
        if value is None or isinstance(value, bool):
            continue
        if isinstance(value, int):
            if value < _INT64_MIN or value > _INT64_MAX:
                raise InvalidInputException(
                    f"parameter at position {index} is out of range for a 64-bit integer"
                )
            continue
        if isinstance(value, str):
            if "\x00" in value:
                raise InvalidInputException(
                    f"string parameter at position {index} contains a NUL byte, which the "
                    "C API cannot bind without truncation"
                )
            continue
        if isinstance(value, (float, bytes, bytearray)):
            continue
        raise InvalidInputException(
            f"unsupported parameter type at position {index}: {type(value).__name__}; "
            "supported types are None, bool, int, float, str, bytes, bytearray"
        )
    return values


def placeholder_count(sql):
    """Count positional placeholders outside quoted literals and comments."""
    count = 0
    index = 0
    length = len(sql)
    while index < length:
        char = sql[index]
        if char in _QUOTED_DELIMITERS:
            index = _skip_quoted(sql, index, char)
        elif _starts_string_prefix(sql, index, _ESCAPE_STRING_PREFIXES):
            index = _skip_escape_string(sql, index + 1)
        elif _starts_string_prefix(sql, index, _STRING_PREFIXES):
            index = _skip_quoted(sql, index + 1, "'")
        elif char == "$" and (index == 0 or not _is_word_char(sql[index - 1])):
            index = _skip_dollar_quoted(sql, index)
        elif char == "-" and sql.startswith("--", index):
            newline = sql.find("\n", index)
            index = length if newline < 0 else newline + 1
        elif char == "/" and sql.startswith("/*", index):
            index = _skip_block_comment(sql, index)
        elif char == "?":
            count += 1
            index += 1
        else:
            index += 1
    return count


def _starts_string_prefix(sql, index, prefixes):
    return (
        sql[index] in prefixes
        and index + 1 < len(sql)
        and sql[index + 1] == "'"
        and (index == 0 or not _is_word_char(sql[index - 1]))
    )


def _is_word_char(char):
    return char.isalnum() or char in ("_", "$") or ord(char) >= 0x80


def _is_dollar_tag_char(char):
    return (char.isascii() and (char.isalnum() or char == "_")) or ord(char) >= 0x80


def _skip_quoted(sql, index, quote):
    index += 1
    while index < len(sql):
        if sql[index] == quote:
            if index + 1 < len(sql) and sql[index + 1] == quote:
                index += 2
                continue
            return index + 1
        index += 1
    return index


def _skip_escape_string(sql, index):
    index += 1
    while index < len(sql):
        char = sql[index]
        if char == "\\" and index + 1 < len(sql):
            index += 2
            continue
        if char == "'":
            if index + 1 < len(sql) and sql[index + 1] == "'":
                index += 2
                continue
            return index + 1
        index += 1
    return index


def _skip_dollar_quoted(sql, index):
    length = len(sql)
    if index + 1 >= length or "0" <= sql[index + 1] <= "9":
        return index + 1
    end = index + 1
    while end < length and _is_dollar_tag_char(sql[end]):
        end += 1
    if end >= length or sql[end] != "$":
        return index + 1
    marker = sql[index : end + 1]
    close = sql.find(marker, end + 1)
    return length if close < 0 else close + len(marker)


def _skip_block_comment(sql, index):
    depth = 0
    while index < len(sql):
        if sql.startswith("/*", index):
            depth += 1
            index += 2
        elif sql.startswith("*/", index):
            depth -= 1
            index += 2
            if depth == 0:
                return index
        else:
            index += 1
    return index
