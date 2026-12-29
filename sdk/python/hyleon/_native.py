"""ctypes binding for the Hyleon C ABI declared in hyleon/hyleon.h."""

from __future__ import annotations

import contextlib
import ctypes
import os
from pathlib import Path

import pyarrow as pa

from ._errors import NativeLibraryError

VOID_P = ctypes.c_void_p
CHAR_P = ctypes.c_char_p
INT = ctypes.c_int
INT64 = ctypes.c_int64
UINT64 = ctypes.c_uint64
DOUBLE = ctypes.c_double
POINTER_CHAR_P = ctypes.POINTER(ctypes.c_char_p)

_CORE_SYMBOLS = (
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
    "hyleon_last_error",
    "hyleon_string_free",
)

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

_SIGNATURES = {
    "hyleon_open": (VOID_P, [CHAR_P, INT, CHAR_P, CHAR_P, POINTER_CHAR_P]),
    "hyleon_close": (None, [VOID_P]),
    "hyleon_execute_setup": (INT, [VOID_P, CHAR_P, POINTER_CHAR_P]),
    "hyleon_query_begin_setup": (
        INT,
        [VOID_P, CHAR_P, ctypes.POINTER(VOID_P), POINTER_CHAR_P],
    ),
    "hyleon_authenticate": (INT, [VOID_P, CHAR_P, CHAR_P, POINTER_CHAR_P]),
    "hyleon_execute": (INT, [VOID_P, CHAR_P, POINTER_CHAR_P]),
    "hyleon_query_begin": (INT, [VOID_P, CHAR_P, ctypes.POINTER(VOID_P), POINTER_CHAR_P]),
    "hyleon_result_next_batch": (
        INT,
        [VOID_P, ctypes.POINTER(VOID_P), ctypes.POINTER(VOID_P), POINTER_CHAR_P],
    ),
    "hyleon_result_destroy": (None, [VOID_P]),
    "hyleon_version": (CHAR_P, []),
    "hyleon_last_error": (CHAR_P, [VOID_P]),
    "hyleon_string_free": (None, [VOID_P]),
    "hyleon_prepare": (INT, [VOID_P, CHAR_P, ctypes.POINTER(VOID_P), POINTER_CHAR_P]),
    "hyleon_bind_null": (INT, [VOID_P, UINT64]),
    "hyleon_bind_bool": (INT, [VOID_P, UINT64, INT]),
    "hyleon_bind_int64": (INT, [VOID_P, UINT64, INT64]),
    "hyleon_bind_double": (INT, [VOID_P, UINT64, DOUBLE]),
    "hyleon_bind_varchar": (INT, [VOID_P, UINT64, CHAR_P]),
    "hyleon_bind_blob": (INT, [VOID_P, UINT64, VOID_P, UINT64]),
    "hyleon_execute_prepared": (INT, [VOID_P, ctypes.POINTER(VOID_P), POINTER_CHAR_P]),
    "hyleon_prepared_destroy": (None, [VOID_P]),
}

_LIBC = ctypes.CDLL(None)
_LIBC.free.argtypes = [VOID_P]
_LIBC.free.restype = None


def default_library_paths():
    """Candidate libhyleon.so files, most specific first."""
    paths = []
    value = os.environ.get("HYLEON_LIBHYLEON_PATH")
    if value:
        paths.append(Path(value).expanduser())
    paths.append(Path(__file__).resolve().parent / "lib" / "libhyleon.so")
    return paths


def find_library(explicit=None):
    """Return the first existing libhyleon.so path."""
    candidates = [Path(explicit).expanduser()] if explicit else default_library_paths()
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    looked = ", ".join(str(path) for path in candidates)
    raise NativeLibraryError(
        "cannot find libhyleon.so; looked at: "
        + looked
        + ". Set HYLEON_LIBHYLEON_PATH to the library built by the Hyleon SDK build "
        "(hyleon/hyleon.h + libhyleon.so from the Hyleon CI package), or install the "
        "hyleon-python wheel that bundles it."
    )


class NativeLibrary:
    """Loaded libhyleon.so plus the C functions this package calls."""

    def __init__(self, path=None):
        self.path = find_library(path)
        try:
            self._lib = ctypes.CDLL(str(self.path), mode=ctypes.RTLD_LOCAL)
        except OSError as error:
            raise NativeLibraryError(
                f"cannot load {self.path}: {error}. libhyleon.so links libduckdb.so; "
                "keep both files in the same directory or set LD_LIBRARY_PATH."
            ) from error
        missing = [name for name in _CORE_SYMBOLS if not hasattr(self._lib, name)]
        if missing:
            raise NativeLibraryError(
                "{} does not export {}; it is not an Hyleon C ABI library. Rebuild "
                "libhyleon.so from the hyleon/hyleon.h build.".format(self.path, ", ".join(missing))
            )
        self._functions = {}
        for name, (restype, argtypes) in _SIGNATURES.items():
            function = getattr(self._lib, name, None)
            if function is None:
                continue
            function.restype = restype
            function.argtypes = argtypes
            self._functions[name] = function
        self._handle = VOID_P()

    def open(self, threads=None, memory_limit=None, temp_directory=None, database=None):
        if self._handle.value:
            return
        error = CHAR_P()
        handle = self._functions["hyleon_open"](
            database.encode("utf-8") if database else None,
            int(threads or 0),
            _encode(memory_limit),
            _encode(temp_directory),
            ctypes.byref(error),
        )
        if not handle:
            raise _QueryFailed(_take_error(self._functions, error), "hyleon_open")
        self._handle = VOID_P(handle)

    def close(self):
        if self._handle.value:
            self._functions["hyleon_close"](self._handle)
            self._handle = VOID_P()

    def version(self):
        text = self._functions["hyleon_version"]()
        return text.decode("utf-8", "replace") if text else ""

    def execute(self, sql):
        """Run a statement whose rows are discarded (SET, ATTACH, DDL)."""
        self._execute_with(self._functions["hyleon_execute"], sql)

    def execute_setup(self, sql):
        """Run a setup statement in the library's privileged context."""
        self._execute_with(self._functions["hyleon_execute_setup"], sql)

    def authenticate(self, role, password):
        error = CHAR_P()
        state = self._functions["hyleon_authenticate"](
            self._handle,
            role.encode("utf-8"),
            password.encode("utf-8"),
            ctypes.byref(error),
        )
        if state != 0:
            raise _QueryFailed(_take_error(self._functions, error), "hyleon_authenticate")

    def _execute_with(self, function, sql):
        error = CHAR_P()
        state = function(self._handle, sql.encode("utf-8"), ctypes.byref(error))
        if state != 0:
            raise _QueryFailed(_take_error(self._functions, error), sql)

    def query(self, sql):
        return self._read_result(self._begin(sql))

    def execute_prepared(self, sql, params):
        if "hyleon_prepare" not in self._functions:
            raise NativeLibraryError(
                f"{self.path} does not export the prepared-statement ABI (hyleon_prepare); "
                "this libhyleon build cannot bind parameters. Rebuild libhyleon.so "
                "from the hyleon/hyleon.h that declares the hyleon_bind_* functions."
            )
        statement = VOID_P()
        error = CHAR_P()
        if (
            self._functions["hyleon_prepare"](
                self._handle, sql.encode("utf-8"), ctypes.byref(statement), ctypes.byref(error)
            )
            != 0
        ):
            raise _QueryFailed(_take_error(self._functions, error), sql)
        try:
            self._bind(statement, params)
            result = VOID_P()
            error = CHAR_P()
            if (
                self._functions["hyleon_execute_prepared"](
                    statement, ctypes.byref(result), ctypes.byref(error)
                )
                != 0
            ):
                raise _QueryFailed(_take_error(self._functions, error), sql)
            return self._read_result(result)
        finally:
            self._functions["hyleon_prepared_destroy"](statement)

    def stream(self, sql):
        return _ResultCursor(self._functions, self._begin(sql))

    def query_setup(self, sql):
        return self._read_result(self._begin_setup(sql))

    def stream_prepared(self, sql, params):
        if "hyleon_prepare" not in self._functions:
            raise NativeLibraryError(
                f"{self.path} does not export the prepared-statement ABI (hyleon_prepare); "
                "this libhyleon build cannot bind parameters. Rebuild libhyleon.so "
                "from the hyleon/hyleon.h that declares the hyleon_bind_* functions."
            )
        statement = VOID_P()
        error = CHAR_P()
        if (
            self._functions["hyleon_prepare"](
                self._handle, sql.encode("utf-8"), ctypes.byref(statement), ctypes.byref(error)
            )
            != 0
        ):
            raise _QueryFailed(_take_error(self._functions, error), sql)
        try:
            self._bind(statement, params)
            result = VOID_P()
            error = CHAR_P()
            if (
                self._functions["hyleon_execute_prepared"](
                    statement, ctypes.byref(result), ctypes.byref(error)
                )
                != 0
            ):
                raise _QueryFailed(_take_error(self._functions, error), sql)
        except BaseException:
            self._functions["hyleon_prepared_destroy"](statement)
            raise
        return _ResultCursor(self._functions, result, statement)

    def _begin(self, sql):
        result = VOID_P()
        error = CHAR_P()
        if (
            self._functions["hyleon_query_begin"](
                self._handle, sql.encode("utf-8"), ctypes.byref(result), ctypes.byref(error)
            )
            != 0
        ):
            raise _QueryFailed(_take_error(self._functions, error), sql)
        return result

    def _begin_setup(self, sql):
        result = VOID_P()
        error = CHAR_P()
        if (
            self._functions["hyleon_query_begin_setup"](
                self._handle, sql.encode("utf-8"), ctypes.byref(result), ctypes.byref(error)
            )
            != 0
        ):
            raise _QueryFailed(_take_error(self._functions, error), sql)
        return result

    def _read_result(self, result):
        cursor = _ResultCursor(self._functions, result)
        batches = []
        try:
            while True:
                batch = cursor.next_batch()
                if batch is None:
                    break
                batches.append(batch)
        finally:
            cursor.close()
        return pa.Table.from_batches(batches) if batches else pa.table({})

    def _bind(self, statement, params):
        f = self._functions
        keep_alive = []
        for index, value in enumerate(params, start=1):
            if value is None:
                state = f["hyleon_bind_null"](statement, index)
            elif isinstance(value, bool):
                state = f["hyleon_bind_bool"](statement, index, 1 if value else 0)
            elif isinstance(value, int):
                state = f["hyleon_bind_int64"](statement, index, value)
            elif isinstance(value, float):
                state = f["hyleon_bind_double"](statement, index, value)
            elif isinstance(value, str):
                state = f["hyleon_bind_varchar"](statement, index, value.encode("utf-8"))
            elif isinstance(value, (bytes, bytearray)):
                buffer = ctypes.create_string_buffer(bytes(value))
                keep_alive.append(buffer)
                state = f["hyleon_bind_blob"](statement, index, buffer, len(value))
            else:
                raise TypeError(
                    f"unsupported parameter type at position {index}: {type(value).__name__}"
                )
            if state != 0:
                message = _last_error(f, self._handle)
                raise _QueryFailed(
                    message or f"parameter {index} could not be bound as {type(value).__name__}",
                    "",
                )


class _ResultCursor:
    """Lazy Arrow batch cursor over one native query result."""

    def __init__(self, functions, result, prepared=None):
        self._functions = functions
        self._result = result
        self._prepared = prepared
        self._closed = False

    def next_batch(self):
        if self._closed:
            return None
        schema = VOID_P()
        array = VOID_P()
        error = CHAR_P()
        state = self._functions["hyleon_result_next_batch"](
            self._result, ctypes.byref(schema), ctypes.byref(array), ctypes.byref(error)
        )
        if state == 0:
            self.close()
            return None
        if state < 0:
            message = _take_error(self._functions, error)
            self.close()
            raise _QueryFailed(message, "")
        return _import_batch(self._functions, schema, array)

    def close(self):
        if self._closed:
            return
        self._closed = True
        self._functions["hyleon_result_destroy"](self._result)
        if self._prepared is not None:
            self._functions["hyleon_prepared_destroy"](self._prepared)
        self._prepared = None

    def __del__(self):
        with contextlib.suppress(Exception):
            self.close()


def _import_batch(functions, schema, array):
    schema_address = schema.value
    array_address = array.value
    try:
        batch = pa.RecordBatch._import_from_c(array_address, schema_address)
    finally:
        _LIBC.free(array_address)
        _LIBC.free(schema_address)
    return batch


class _QueryFailed(Exception):
    """Internal signal carrying the engine message and the failed SQL."""

    def __init__(self, message, sql):
        super().__init__(message)
        self.message = message
        self.sql = sql


def _last_error(functions, handle):
    if "hyleon_last_error" not in functions or not handle.value:
        return ""
    text = functions["hyleon_last_error"](handle)
    return text.decode("utf-8", "replace") if text else ""


def _take_error(functions, error):
    pointer = ctypes.cast(error, VOID_P).value
    if not pointer:
        return ""
    try:
        return ctypes.cast(pointer, CHAR_P).value.decode("utf-8", "replace")
    finally:
        functions["hyleon_string_free"](pointer)


def _encode(value):
    return value.encode("utf-8") if value else None
