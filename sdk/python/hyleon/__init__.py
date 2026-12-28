"""hyleon: minimal Python client for the Hyleon analytical engine.

The public surface is deliberately small:

    import hyleon
    con = hyleon.connect(profile="local")
    table = con.sql("SELECT 1 AS answer")
    con.close()

See README.md for profiles, credentials, and the relation to duckdb-python.
"""

from __future__ import annotations

from ._connection import Connection, connect
from ._errors import (
    HyleonError,
    BinderException,
    CatalogException,
    ConfigurationError,
    ConstraintException,
    ConversionException,
    DatabaseError,
    DataError,
    IntegrityError,
    InvalidInputException,
    IOException,
    NativeLibraryError,
    NotImplementedException,
    OperationalError,
    OutOfMemoryException,
    OutOfRangeException,
    ParserException,
    PermissionException,
    ProgrammingError,
    SerializationException,
    TransactionException,
)
from ._version import __version__

__all__ = [
    "HyleonError",
    "BinderException",
    "CatalogException",
    "ConfigurationError",
    "Connection",
    "ConstraintException",
    "ConversionException",
    "DataError",
    "DatabaseError",
    "IOException",
    "IntegrityError",
    "InvalidInputException",
    "NativeLibraryError",
    "NotImplementedException",
    "OperationalError",
    "OutOfMemoryException",
    "OutOfRangeException",
    "ParserException",
    "PermissionException",
    "ProgrammingError",
    "SerializationException",
    "TransactionException",
    "__version__",
    "connect",
]
