"""Error types, version, and library discovery failures."""

import pytest

import hyleon


def test_unknown_table_raises_catalog_exception(local_connection):
    with pytest.raises(hyleon.CatalogException) as caught:
        local_connection.sql("SELECT * FROM memory.main.does_not_exist")
    error = caught.value
    assert isinstance(error, hyleon.HyleonError)
    assert isinstance(error, hyleon.ProgrammingError)
    assert isinstance(error, hyleon.DatabaseError)
    assert "does not exist" in str(error)
    assert error.sql.startswith("SELECT * FROM memory.main.does_not_exist")


def test_syntax_error_raises_parser_exception(local_connection):
    with pytest.raises(hyleon.ParserException):
        local_connection.sql("SELEC 1")


def test_unknown_column_raises_binder_exception(local_connection):
    with pytest.raises(hyleon.BinderException):
        local_connection.sql("SELECT missing_column FROM range(1)")


def test_missing_library_raises_native_library_error():
    with pytest.raises(hyleon.NativeLibraryError) as caught:
        hyleon.connect(
            profile="local",
            library_path="/nonexistent/libhyleon.so",
            metadata_path="/tmp/hyleon-python-test/metadata.duckdb",
            temp_directory="/tmp/hyleon-python-test/tmp",
            role="hyleon",
            password="hyleon-local-password",
        )
    assert "cannot find libhyleon.so" in str(caught.value)


def test_version_is_exposed():
    assert hyleon.__version__ == "0.1.0"


def test_library_exports_the_core_abi(library_path):
    import ctypes

    library = ctypes.CDLL(library_path)
    for name in (
        "hyleon_open",
        "hyleon_close",
        "hyleon_execute_setup",
        "hyleon_query_begin_setup",
        "hyleon_authenticate",
        "hyleon_execute",
        "hyleon_query_begin",
        "hyleon_result_next_batch",
        "hyleon_result_destroy",
        "hyleon_version",
        "hyleon_string_free",
    ):
        assert hasattr(library, name), name
