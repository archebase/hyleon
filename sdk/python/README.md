# hyleon-python

The Python client for Hyleon. It loads the Hyleon runtime (`libhyleon.so`, which contains the engine and
the physical_ai extensions) directly in-process and reads and writes Lance data on object storage or
local paths with SQL; it does not require a running hyleon-server.

## Installation

Build a wheel with the native libraries from the repository root:

    cmake -S . -B build/release -DHYLEON_BUILD_PYTHON_SDK=ON
    cmake --build build/release --target hyleon
    cd sdk/python
    scripts/build_wheel.sh \
        --lib ../../build/release/src/hyleon/libhyleon.so \
        --duckdb-lib ../../build/release/vendor/duckdb/src/libduckdb.so
    pip install dist/hyleon_python-*.whl

`libhyleon.so` is a thin C API layer that depends at runtime on `libduckdb.so` (the engine and
extensions live inside it). Both files must be in the same directory; the wheel bundles them together,
and the build script sets `libhyleon.so`'s RUNPATH to `$ORIGIN`.

The native libraries can also live outside the wheel and be selected with the `library_path`
argument to `connect()`:

    hyleon.connect(library_path="/path/to/libhyleon.so")

`libduckdb.so` must be in the same directory as `libhyleon.so`, or be available through
`LD_LIBRARY_PATH`.

Dependencies: Linux x86_64, glibc no older than the build host, Python 3.11 or newer, and pyarrow 14 or
newer. Release wheels should be built against the oldest glibc supported by the target environment.

## Version and platform tags

Wheel names follow `hyleon_python-<version>-py3-none-manylinux_2_36_x86_64.whl`:

- `version` follows PEP 440. Release tag mapping: `v0.1.0` → `0.1.0`, `v0.1.0-rc.5` → `0.1.0rc5`.
- `manylinux_2_36_x86_64` is the ABI baseline enforced by release builds (glibc 2.36, GLIBCXX 3.4.30,
  CXXABI 1.3.13). pip rejects the wheel outright on older glibc instead of installing it and failing
  with missing symbols at import time.
- The build host must be Debian 12. Building on newer glibc is a release error, not a reason to change
  the tag.
- `HYLEON_PYTHON_PLATFORM_TAG` is for local experiments only. For example, set it to `linux_x86_64`
  when building a private wheel on a glibc 2.39 machine; do not publish that wheel.

Release builds compile `libhyleon.so` in the same build tree, then call this directory's
`scripts/build_wheel.sh` to place the wheel in the release artifacts directory. The wheel is uploaded
with the source, library and server archives and recorded in `SHA256SUMS` and the release manifest.

`build_wheel.sh` excludes `__pycache__` and `.pyc` files and validates the output with
`scripts/check_wheel.py`: every file in the wheel is listed in `RECORD` with a matching digest and size,
no Python bytecode is present, and both native libraries are included. On validation failure the script
exits with an error so an invalid wheel never enters the release artifacts.

## Installing a release wheel

Install a wheel from a release artifact by its fixed version:

    pip install /path/to/hyleon_python-<version>-*.whl

- A version cannot be republished; publish a new version for changes.
- Do not put personal tokens in scripts or images; inject installation credentials from the deployment
  environment.

## Minimal usage

    import hyleon

    con = hyleon.connect()
    print(con.sql("SELECT 1 AS answer").to_pylist())
    con.execute("CREATE TABLE t (a INTEGER)")   # DDL returns an empty Table
    con.close()

`connect()` supports the `with` statement; connections are not thread-safe, so use one connection per
thread.

## Default configuration

`hyleon-python` reads the same Hyleon TOML configuration schema as `hyleon-server`, covering
both data planes: `[metadata_store]` for the metadata store (DuckDB or PostgreSQL) and
`[object_store]` for the object store (AWS S3, Volcengine TOS, or another S3-compatible
service). Configuration comes from an explicit `config_path=...`, otherwise `./hyleon.toml`,
otherwise the packaged `hyleon.toml`; explicit `connect()` arguments override file values.
The package defaults are an offline local setup with no network access:

| Setting | Default |
| --- | --- |
| metadata | DuckDB local file at ~/.cache/hyleon/metadata.duckdb |
| auth | user `hyleon`; password from `auth.password`, `auth.bootstrap_password_file`, or `password=` |
| threads | min(CPU cores, 32) |
| memory_limit | 8GB |
| temp_directory | ~/.cache/hyleon/tmp |
| grammar_extensions | ["physical_ai"] |
| object_store | empty until `[object_store]` is configured |

Only one process can open a local metadata file at a time.

## Connecting to the PostgreSQL metadata backend

```toml
[metadata_store]
type = "postgres"
dsn = "postgresql://hyleon@db.example.invalid:5432/hyleon"
```

```python
import hyleon

with hyleon.connect(
    config_path="hyleon.toml",
    catalogs=[{"name": "analytics", "ownership": "read-only"}],
) as con:
    con.sql("SELECT count(*) FROM analytics.public.events")
```

- Catalogs are stored in the metadata store and created with SQL, or attached explicitly through
  the `catalogs` argument; the configuration file has no catalog section.
- With a PostgreSQL metadata backend, a catalog can be specified by name only; the engine resolves
  its location and id during `ATTACH` through `HYLEON_CATALOG_NAME`, matching the
  `HYLEON_CATALOG_ID` binding hyleon-server uses.
- Only a local catalog absent from the metadata store needs an explicit `location`.
- When only `metadata_path=` or `metadata_dsn=` is passed, the backend is inferred: a file path selects
  the local file backend and a DSN selects PostgreSQL.

Explicit connection overrides:

    con = hyleon.connect(
        metadata_dsn="postgresql://hyleon@localhost/hyleon",
        threads=8,
        memory_limit="16GB",
        catalogs=[{"name": "analytics"}],
        object_store={"region": "us-east-1", "endpoint_url": "https://s3.example.com"},
    )

## Object storage credentials

Object store connection settings live in the same Hyleon configuration file under
`[object_store]`, using standard S3/AWS setting names. The SDK passes them to the engine as a
Lance secret instead of writing process environment variables.

```toml
[object_store]
endpoint_url = "https://tos-s3-cn-beijing.volces.com"
region = "cn-beijing"
access_key_id = "..."
secret_access_key = "..."
# AWS-style S3 endpoints usually use virtual-hosted style; set true for path-style access.
path_style_access = false
# allow_http = true
# session_token = "..."
```

The engine passes the same fields to Lance as `access_key_id`, `secret_access_key`,
`session_token`, `region`, `endpoint`, and `virtual_hosted_style_request`. For AWS S3 use the
regional S3 endpoint; for Volcengine TOS use the TOS S3-compatible endpoint and region. Keep the
configuration file readable only by its owner; never commit credentials.

## Common errors

| Exception | Meaning and next step |
| --- | --- |
| ConfigurationError | The configuration or DSN is incomplete; use `connect()` locally or set `metadata_store.dsn` |
| NativeLibraryError | The native library cannot be found or loaded; pass `library_path=` or check `hyleon/lib/` in the wheel |
| CatalogException | The table or catalog does not exist; inspect attached objects through `information_schema.tables` first |
| PermissionException | A write was attempted on a read-only catalog; connect to a writable catalog for writes |
| BinderException / ParserException | SQL or parameters are invalid; the exception message includes the original SQL |
| IOException | Object storage access failed; check credentials, endpoint, region and bucket prefix |

All exceptions inherit from `hyleon.HyleonError`.

## Relationship to duckdb-python

The public API is a trimmed version of duckdb-python's core usage, keeping only connect, sql, execute
and close:

- `duckdb.connect()` returns a connection and `execute()` returns the connection itself; call
  `fetch_arrow_table()` to read results. Here `sql()` and `execute()` return a `pyarrow.Table` directly.
- `duckdb.sql()` returns a Relation; there is no Relation here. Write aggregations, joins and other
  queries directly in SQL.
- duckdb-python builds a pybind11/nanobind extension; this package calls Hyleon's C ABI through ctypes,
  so the wheel only needs one `.so`.
- It does not implement DB-API (cursor/fetchone), pandas/polars, ADBC, Jupyter integration, replacement
  scans or a filesystem API.

## numpy and pandas

The only core dependency is pyarrow. Optional conversions provide arrays or DataFrames:

    arrays = con.fetch_numpy("SELECT device_time_ns, vector_x FROM ...")  # dict[str, np.ndarray]
    frame = con.fetch_pandas("SELECT * FROM episode_catalog")               # pandas.DataFrame

Both are convenience methods: `fetch_numpy` and `fetch_pandas` first materialize a Table, so they fit
small and medium results and episode-level feature tables. For large results, stream with
`fetch_record_batch()` first and convert to numpy batch by batch. numpy and pandas are not core
dependencies; when missing, the corresponding method reports a clear error. Install them with:

    pip install hyleon-python[numpy]    # or [pandas]

## Streaming reads

Do not fetch large results with `sql()` at once; iterate with `fetch_record_batch()` over Arrow record
batches so only the current batch stays in memory:

    with hyleon.connect(config_path="hyleon.toml") as con:
        with con.fetch_record_batch("SELECT * FROM analytics.public.events") as reader:
            for batch in reader:          # pyarrow.RecordBatch
                consume(batch)

`sql()` and `execute()` still return the complete `pyarrow.Table`, which fits small results and DDL;
call `reader.read_all()` explicitly when you need the whole table.

## Limitations

- `sql()` and `execute()` materialize the full result in memory; use `fetch_record_batch()` for large
  results.
- Parameters support only positional `?` placeholders with `None`, `bool`, `int`, `float`, `str` and
  `bytes` values through libhyleon's `hyleon_prepare`/`hyleon_bind_*`/`hyleon_execute_prepared`. If
  the libhyleon build lacks these symbols, `sql()` with parameters raises `NativeLibraryError` and
  names the missing symbols.
- A local metadata file cannot be shared by multiple processes; use PostgreSQL for a shared registry.
- Read-only catalogs are implemented with `LANCE_READ_ONLY true`; the engine reports
  `PermissionException` for writes.
