"""Connection object and the connect() entry point."""

from __future__ import annotations

import contextlib
from pathlib import Path

from . import _native
from ._errors import HyleonError, ConfigurationError, InvalidInputException, error_from_message
from ._params import placeholder_count, validate_params
from ._profiles import Catalog, apply_s3_environment, resolve_config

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
    def profile(self):
        return self._config.profile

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
        return f"<hyleon.Connection profile={self.profile!r} {state}>"

    def _require_open(self):
        if self._closed:
            raise HyleonError("the connection is closed; call connect() for a new session")

    def _setup(self):
        config = self._config
        for statement in _setup_statements(config):
            self._run_setup(statement)
        self._authenticate()
        for catalog in config.catalogs:
            self._run_setup(_attach_statement(self._resolve_catalog(catalog)))

    def _resolve_catalog(self, catalog):
        """Resolve a catalog from the metadata store when it is registered there.

        The server attaches every catalog with HYLEON_CATALOG_ID so table names and
        snapshots come from the metadata store, not from the Lance directory
        listing. A location is only needed when the registry does not know the
        catalog yet (a local or not yet registered catalog).
        """
        if self._config.metadata_backend != "postgres":
            return catalog
        rows = self._setup_query(
            "SELECT id, location FROM __hyleon_database_list() WHERE database_name = "
            + _quote_literal(catalog.name)
        ).to_pylist()
        if rows:
            resolved = rows[0]
            location = str(resolved["location"]) if resolved["location"] is not None else None
            return Catalog(
                name=catalog.name,
                location=location,
                read_only=catalog.read_only,
                catalog_id=int(resolved["id"]),
            )
        if catalog.location is None:
            raise ConfigurationError(
                f"catalog {catalog.name!r} is not in the metadata store and has no location; "
                "register the catalog or pass location=..."
            )
        return catalog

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
    profile=None,
    *,
    metadata_backend=None,
    metadata_dsn=None,
    metadata_path=None,
    catalogs=None,
    threads=None,
    memory_limit=None,
    temp_directory=None,
    settings=None,
    s3=None,
    role=None,
    password=None,
    library_path=None,
    profiles_path=None,
):
    """Open a connection with the given profile and overrides.

    Precedence is explicit argument, then environment variable, then profile.
    """
    config = resolve_config(
        profile,
        metadata_backend=metadata_backend,
        metadata_dsn=metadata_dsn,
        metadata_path=metadata_path,
        catalogs=catalogs,
        threads=threads,
        memory_limit=memory_limit,
        temp_directory=temp_directory,
        settings=settings,
        s3=s3,
        role=role,
        password=password,
        profiles_path=profiles_path,
    )
    if config.role is None or not str(config.role).strip():
        raise ConfigurationError(
            "role is required; pass role=..., set HYLEON_ROLE, or configure role in the profile"
        )
    if config.password is None or config.password == "":
        raise ConfigurationError(
            "password is required; pass password=... or set the variable named by the profile's "
            "password_env"
        )
    apply_s3_environment(config.s3)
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
    if config.grammar_extensions:
        statements.append(
            "SET active_grammar_extensions = [{}]".format(
                ", ".join(_quote_literal(extension) for extension in config.grammar_extensions)
            )
        )
    return statements


def _attach_statement(catalog):
    """ATTACH a catalog, with the registry id when the metadata backend gave one.

    HYLEON_CATALOG_ID is what the Hyleon server sends, and it is the difference
    between reading the table metadata from the metadata store and listing the
    Lance directory: without it a renamed table is invisible and the engine has
    no registry statistics to prune with.
    """
    if catalog.catalog_id is None:
        return "ATTACH IF NOT EXISTS {location} AS {name} {options}".format(
            location=_quote_literal(catalog.location),
            name=_quote_identifier(catalog.name),
            options=_USING_LANCE_ATTACH.format(
                lance_read_only="true" if catalog.read_only else "false"
            ),
        )
    return (
        "ATTACH IF NOT EXISTS {location} AS {name} (TYPE LANCE, READ_ONLY false, "
        "LANCE_READ_ONLY {lance_read_only}, HYLEON_CATALOG_ID {catalog_id})"
    ).format(
        location=_quote_literal(catalog.location),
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
