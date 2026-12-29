"""Error types for :mod:`hyleon`.

The hierarchy mirrors duckdb-python's public names for the subset of
exceptions Hyleon can raise, so callers can catch the same classes.
"""

from __future__ import annotations

import re


class HyleonError(Exception):
    """Base class for every error raised by hyleon."""


class ConfigurationError(HyleonError):
    """The profile, environment, or explicit option set cannot be resolved."""


class NativeLibraryError(HyleonError):
    """The Hyleon native library or a required C symbol is unavailable."""


class DatabaseError(HyleonError):
    """An error reported by the Hyleon engine."""


class DataError(DatabaseError):
    """A value cannot be converted to or from the engine."""


class OperationalError(DatabaseError):
    """The engine could not run the statement for an operational reason."""


class IntegrityError(DatabaseError):
    """A constraint, transaction, or catalog-integrity rule was violated."""


class ProgrammingError(DatabaseError):
    """The statement or its parameters are wrong for the current session."""


class BinderException(ProgrammingError):
    """A name or type could not be bound."""


class CatalogException(ProgrammingError):
    """A catalog object is missing or already exists."""


class ParserException(ProgrammingError):
    """The SQL text could not be parsed."""


class PermissionException(ProgrammingError):
    """The engine refused the operation for permission reasons."""


class ConstraintException(IntegrityError):
    """A table constraint was violated."""


class ConversionException(DataError):
    """A value cannot be converted to the requested type."""


class IOException(OperationalError):
    """An input/output operation failed."""


class InvalidInputException(ProgrammingError):
    """An argument value is not valid."""


class NotImplementedException(HyleonError):
    """The engine or this package does not implement the feature."""


class OutOfMemoryException(OperationalError):
    """The engine ran out of memory."""


class OutOfRangeException(DataError):
    """A value is outside the range of its type."""


class SerializationException(IntegrityError):
    """Concurrent changes conflict with the statement."""


class TransactionException(IntegrityError):
    """A transaction is in an invalid state."""


_ERROR_PREFIXES = (
    ("Binder Error", BinderException),
    ("Catalog Error", CatalogException),
    ("Parser Error", ParserException),
    ("Permission Error", PermissionException),
    ("Constraint Error", ConstraintException),
    ("Conversion Error", ConversionException),
    ("Out of Range Error", OutOfRangeException),
    ("Out of Memory Error", OutOfMemoryException),
    ("IO Error", IOException),
    ("Invalid Input Error", InvalidInputException),
    ("Not implemented Error", NotImplementedException),
    ("Serialization Error", SerializationException),
    ("Transaction Error", TransactionException),
    ("TransactionContext Error", TransactionException),
)


_WRAPPER = re.compile(r"^hyleon_[a-z_]+:\s*")

_SQLSTATE_PREFIX = re.compile(r"^([0-9A-Z]{5}):\s*")

_SQLSTATE_ERRORS = {
    "28000": OperationalError,
    "28P01": OperationalError,
    "42501": PermissionException,
    "25006": PermissionException,
    "42710": IntegrityError,
    "2BP01": IntegrityError,
    "0A000": NotImplementedException,
    "42601": ParserException,
}


def error_from_message(message: str, sql: str | None = None) -> DatabaseError:
    """Map an engine error message to the matching exception class."""
    text = message.strip()
    while True:
        stripped = _WRAPPER.sub("", text, count=1)
        if stripped == text:
            break
        text = stripped
    for prefix, error_type in _ERROR_PREFIXES:
        if text.startswith(prefix):
            error = error_type(text)
            error.sql = sql
            return error
    match = _SQLSTATE_PREFIX.match(text)
    if match and match.group(1) in _SQLSTATE_ERRORS:
        error = _SQLSTATE_ERRORS[match.group(1)](text)
        error.sql = sql
        return error
    error = DatabaseError(text)
    error.sql = sql
    return error
