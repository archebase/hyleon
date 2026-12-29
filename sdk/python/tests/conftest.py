"""Shared fixtures.

Tests run against libhyleon.so from hyleon/lib or the [python_sdk] library_path
in the repository's test-config.toml. No test needs network access.
"""

import ctypes
from pathlib import Path
import tomllib

import pytest

import hyleon

LOCAL_ROLE = "hyleon"
LOCAL_PASSWORD = "hyleon-local-password"


def _configured_library():
    config = Path(__file__).resolve().parents[3] / "test-config.toml"
    if not config.is_file():
        return None
    try:
        data = tomllib.loads(config.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    value = (data.get("python_sdk") or {}).get("library_path")
    return str(Path(value).expanduser()) if value else None


_PREPARED_SYMBOLS = (
    "hyleon_prepare",
    "hyleon_bind_null",
    "hyleon_bind_bool",
    "hyleon_bind_int64",
    "hyleon_bind_double",
    "hyleon_bind_varchar",
    "hyleon_bind_blob",
    "hyleon_execute_prepared",
    "hyleon_prepared_destroy",
)


def _library_path():
    candidates = (
        _configured_library(),
        str(Path(__file__).resolve().parent.parent / "hyleon" / "lib" / "libhyleon.so"),
    )
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return candidate
    return None


@pytest.fixture(scope="session")
def library_path():
    path = _library_path()
    if path is None:
        pytest.skip("no libhyleon.so; set [python_sdk] library_path in test-config.toml")
    return path


@pytest.fixture(scope="session")
def prepared_api(library_path):
    """Skip parameter tests when the libhyleon build predates the prepared ABI."""
    library = ctypes.CDLL(library_path)
    missing = [name for name in _PREPARED_SYMBOLS if not hasattr(library, name)]
    if missing:
        pytest.skip("libhyleon build lacks the prepared API: " + ", ".join(missing))
    return library


@pytest.fixture()
def local_connection(tmp_path, library_path):
    connection = hyleon.connect(
        metadata_path=str(tmp_path / "metadata.duckdb"),
        temp_directory=str(tmp_path / "tmp"),
        threads=2,
        memory_limit="1GB",
        role=LOCAL_ROLE,
        password=LOCAL_PASSWORD,
        library_path=library_path,
    )
    try:
        yield connection
    finally:
        connection.close()
