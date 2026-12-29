"""Connection object and the connect() entry point."""

from __future__ import annotations

import contextlib
from pathlib import Path

from . import _native
from ._errors import (
    ConfigurationError,
    HyleonError,
    InvalidInputException,
    error_from_message,
)
from ._params import placeholder_count, validate_params
from ._config import resolve_config

_USING_LANCE_ATTACH = "(TYPE LANCE, READ_ONLY false, LANCE_READ_ONLY {lance_read_only})"


class ArrowBatchReader:
    """Lazy iterator over Arrow record batches of one query result.

    The native result cursor is consumed on demand, so memory is bounded by one
    batch instead of the full result. Close the reader (or exhaust it) to release
    the cursor; use it as a context manager when early exit is possible.
    """

    def __init__(self, cursor):
        self._cursor = cursor
        self._closed = False

    def __iter__(self):
        return self

    def __next__(self):
        if self._closed:
            raise StopIteration
        try:
            batch = self._cursor.next_batch()
        except _native._QueryFailed as failure:
            self.close()
            raise error_from_message(failure.message, failure.sql)
        if batch is None:
            self.close()
            raise StopIteration
        return batch

    def read_all(self):
        """Materialise every batch into one pyarrow Table (explicit opt-in)."""
        import pyarrow as pa

        batches = list(self)
        return pa.Table.from_batches(batches) if batches else pa.table({})

    @property
    def closed(self):
        return self._closed

    def close(self):
        if self._closed:
            return
        self._closed = True
        self._cursor.close()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        self.close()
        return False

    def __del__(self):
        with contextlib.suppress(Exception):
            self.close()


class Connection:
    """A single Hyleon session.

    The object is not thread-safe. Use one connection per thread.
    """

    def __init__(self, native, config):
        self._native = native
        self._config = config
        self._closed = False

    @property
    def config_path(self):
        return self._config.config_path

    @property
    def role(self):
        return self._config.role

    @property
    def catalogs(self):
        return self._config.catalogs

    @property
    def closed(self):
        return self._closed

    @property
    def engine_version(self):
        """Version string reported by libhyleon, e.g. hyleon-python/x duckdb/y."""
        return self._native.version()

    def sql(self, sql, params=None):
        """Run one statement and return its result as a pyarrow.Table."""
        self._require_open()
        if not isinstance(sql, str) or not sql.strip():
            raise InvalidInputException("sql must be a non-empty string")
        values = validate_params(params)
        try:
            if values:
                expected = placeholder_count(sql)
                if expected != len(values):
                    raise InvalidInputException(
                        f"the statement has {expected} positional placeholder(s) but {len(values)} "
                        "parameter(s) were given"
                    )
                return self._native.execute_prepared(sql, values)
            return self._native.query(sql)
        except _native._QueryFailed as failure:
            raise error_from_message(failure.message, failure.sql)

    def fetch_record_batch(self, sql, params=None):
        """Run one query and stream its result as Arrow record batches.

        This is the low-memory path: one native batch is imported per iteration.
        Use sql() when the full result fits in memory.
        """
        self._require_open()
        if not isinstance(sql, str) or not sql.strip():
            raise InvalidInputException("sql must be a non-empty string")
        values = validate_params(params)
        try:
            if values:
                expected = placeholder_count(sql)
                if expected != len(values):
                    raise InvalidInputException(
                        f"the statement has {expected} positional placeholder(s) but {len(values)} "
                        "parameter(s) were given"
                    )
                cursor = self._native.stream_prepared(sql, values)
            else:
                cursor = self._native.stream(sql)
        except _native._QueryFailed as failure:
            raise error_from_message(failure.message, failure.sql)
        return ArrowBatchReader(cursor)

    def fetch_numpy(self, sql, params=None):
        """Run one query and return its columns as numpy arrays.

        Requires numpy. BLOB/list/struct columns become object arrays; numeric and
        timestamp columns keep their Arrow dtype where numpy can represent it.
        """
        try:
            import numpy  # noqa: F401
        except ImportError as error:
            raise HyleonError(
                "fetch_numpy needs numpy; install it with 'pip install numpy'"
            ) from error
        table = self.sql(sql, params)
        return {
            name: table.column(name).to_numpy(zero_copy_only=False) for name in table.column_names
        }

    def fetch_pandas(self, sql, params=None):
        """Run one query and return a pandas DataFrame.

        Requires pandas. For large results prefer fetch_record_batch() and convert
        one batch at a time.
        """
        try:
            import pandas  # noqa: F401
        except ImportError as error:
            raise HyleonError(
                "fetch_pandas needs pandas; install it with 'pip install pandas'"
            ) from error
        return self.sql(sql, params).to_pandas()

    def execute(self, sql, params=None):
        """Alias of sql(); DDL and INSERT return an empty table."""
        return self.sql(sql, params)

    def close(self):
        """Close the session. Safe to call more than once."""
        if self._closed:
            return
        self._closed = True
        self._native.close()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        self.close()
        return False

    def __del__(self):
        with contextlib.suppress(Exception):
            self.close()

    def __repr__(self):
        state = "closed" if self._closed else "open"
        return f"<hyleon.Connection config={self.config_path!r} {state}>"

    def _require_open(self):
        if self._closed:
            raise HyleonError("the connection is closed; call connect() for a new session")

    def _setup(self):
        config = self._config
        for statement in _setup_statements(config):
            self._run_setup(statement)
        self._authenticate()
        for catalog in config.catalogs:
            self._run_setup(
                _attach_statement(
                    catalog, resolve_catalog_name=config.metadata_backend == "postgres"
                )
            )

    def _run_setup(self, statement):
        try:
            self._native.execute_setup(statement)
        except _native._QueryFailed as failure:
            message = failure.message
            raise error_from_message(
                f"configuration statement failed: {statement}\n{message}",
                statement,
            )

    def _authenticate(self):
        try:
            self._native.authenticate(self._config.role, self._config.password)
        except _native._QueryFailed as failure:
            raise error_from_message(failure.message, failure.sql) from None

    def _setup_query(self, sql):
        try:
            return self._native.query_setup(sql)
        except _native._QueryFailed as failure:
            raise error_from_message(failure.message, failure.sql) from None


def connect(
    config_path=None,
    *,
    metadata_backend=None,
    metadata_dsn=None,
    metadata_path=None,
    catalogs=None,
    threads=None,
    memory_limit=None,
    temp_directory=None,
    settings=None,
    object_storage=None,
    role=None,
    password=None,
    library_path=None,
):
    """Open a connection with the given Hyleon configuration file and overrides.

    Precedence is explicit argument, then configuration file, then local defaults.
    """
    config = resolve_config(
        config_path,
        metadata_backend=metadata_backend,
        metadata_dsn=metadata_dsn,
        metadata_path=metadata_path,
        catalogs=catalogs,
        threads=threads,
        memory_limit=memory_limit,
        temp_directory=temp_directory,
        settings=settings,
        object_storage=object_storage,
        role=role,
        password=password,
    )
    if config.role is None or not str(config.role).strip():
        raise ConfigurationError(
            "role is required; pass role=... or configure auth.user or auth.bootstrap_role in "
            "the Hyleon configuration file"
        )
    if config.password is None or config.password == "":
        raise ConfigurationError(
            "password is required; pass password=... or configure auth.password or "
            "auth.bootstrap_password_file in the Hyleon configuration file"
        )
    _ensure_directory(config.temp_directory)
    if config.metadata_path:
        _ensure_directory(str(Path(config.metadata_path).parent))
    native = _native.NativeLibrary(library_path)
    native.open(
        threads=config.threads,
        memory_limit=config.memory_limit,
        temp_directory=config.temp_directory,
    )
    connection = Connection(native, config)
    try:
        connection._setup()
    except BaseException:
        connection.close()
        raise
    return connection


def _setup_statements(config):
    statements = [
        f"SET GLOBAL hyleon_metadata_backend = {_quote_literal(config.metadata_backend)}",
    ]
    if config.metadata_backend == "postgres":
        statements.append(f"SET GLOBAL hyleon_metadata_dsn = {_quote_literal(config.metadata_dsn)}")
    else:
        statements.append(
            f"SET GLOBAL hyleon_metadata_path = {_quote_literal(config.metadata_path)}"
        )
    for key, value in config.settings.items():
        statements.append(f"SET GLOBAL {_quote_identifier(key)} = {_quote_literal(value)}")
    statements.append("SET GLOBAL enable_global_s3_configuration = false")
    if config.grammar_extensions:
        statements.append(
            "SET active_grammar_extensions = [{}]".format(
                ", ".join(_quote_literal(extension) for extension in config.grammar_extensions)
            )
        )
    statements.extend(_object_storage_secret_statements(config.object_storage))
    return statements


def _object_storage_secret_statements(storage):
    if not storage.configured():
        return []
    options = []
    for key, value in (
        ("access_key_id", storage.access_key_id),
        ("secret_access_key", storage.secret_access_key),
        ("session_token", storage.session_token),
        ("region", storage.region),
        ("endpoint", storage.endpoint_url),
    ):
        if value:
            options.append(f"{key} {_quote_literal(value)}")
    options.append(
        "virtual_hosted_style_request "
        + _quote_literal("false" if storage.path_style_access else "true")
    )
    if storage.allow_http:
        options.append("allow_http 'true'")
    statements = [
        "CREATE OR REPLACE SECRET hyleon_object_storage (TYPE lance, PROVIDER config, {})".format(
            ", ".join(options)
        )
    ]
    s3_options = []
    for key, value in (
        ("KEY_ID", storage.access_key_id),
        ("SECRET", storage.secret_access_key),
        ("SESSION_TOKEN", storage.session_token),
        ("REGION", storage.region),
        ("ENDPOINT", storage.endpoint_url),
    ):
        if value:
            s3_options.append(f"{key} {_quote_literal(value)}")
    s3_options.append(
        "URL_STYLE " + _quote_literal("path" if storage.path_style_access else "vhost")
    )
    if storage.allow_http:
        s3_options.append("USE_SSL false")
    statements.append(
        "CREATE OR REPLACE SECRET hyleon_object_storage_s3 (TYPE s3, {})".format(
            ", ".join(s3_options)
        )
    )
    return statements


def _attach_statement(catalog, resolve_catalog_name=False):
    """ATTACH a catalog, with the registry id when the metadata backend gave one.

    HYLEON_CATALOG_ID is what the Hyleon server sends. When only a catalog name
    is known, HYLEON_CATALOG_NAME makes the engine resolve the registry row
    during ATTACH. Without either option the engine attaches the location as a
    Lance directory and has no registry metadata.
    """
    location = "" if catalog.location is None else catalog.location
    if catalog.catalog_id is None:
        options = _USING_LANCE_ATTACH.format(
            lance_read_only="true" if catalog.read_only else "false"
        )
        if resolve_catalog_name:
            options = options[:-1] + f", HYLEON_CATALOG_NAME {_quote_literal(catalog.name)})"
        return f"ATTACH IF NOT EXISTS {_quote_literal(location)} AS {_quote_identifier(catalog.name)} {options}"
    return (
        "ATTACH IF NOT EXISTS {location} AS {name} (TYPE LANCE, READ_ONLY false, "
        "LANCE_READ_ONLY {lance_read_only}, HYLEON_CATALOG_ID {catalog_id})"
    ).format(
        location=_quote_literal(location),
        name=_quote_identifier(catalog.name),
        lance_read_only="true" if catalog.read_only else "false",
        catalog_id=int(catalog.catalog_id),
    )


def _quote_literal(value):
    if isinstance(value, bool):
        return "TRUE" if value else "FALSE"
    if isinstance(value, (int, float)):
        return repr(value)
    text = str(value)
    return "'" + text.replace("'", "''") + "'"


def _quote_identifier(name):
    return '"' + str(name).replace('"', '""') + '"'


def _ensure_directory(path):
    if not path:
        return
    try:
        Path(path).mkdir(parents=True, exist_ok=True)
    except OSError as error:
        raise HyleonError(f"cannot create directory {path}: {error}") from error
