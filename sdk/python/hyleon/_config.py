"""Hyleon configuration loading and resolution for the Python SDK.

hyleon-python reads the same Hyleon TOML configuration schema as
hyleon-server. The SDK uses the [metadata_store], [auth], [engine] and [object_store]
sections; server-only sections are accepted and ignored.
Explicit connect() arguments override values from the configuration file.
"""

from __future__ import annotations

import os
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path

from ._errors import ConfigurationError

try:
    import tomllib
except ImportError:
    try:
        import tomli as tomllib
    except ImportError:  # pragma: no cover - requires a broken install
        tomllib = None

PACKAGE_CONFIG = Path(__file__).with_name("hyleon.toml")
DEFAULT_METADATA_PATH = "~/.cache/hyleon/metadata.duckdb"
DEFAULT_TEMP_DIRECTORY = "~/.cache/hyleon/tmp"
DEFAULT_MEMORY_LIMIT = "8GB"
DEFAULT_THREADS_CAP = 32
DEFAULT_ROLE = "hyleon"
DEFAULT_SETTINGS = {"allow_community_extensions": False}
METADATA_BACKENDS = ("duckdb", "postgres")

TOP_LEVEL_SECTIONS = frozenset(
    {
        "server",
        "auth",
        "metadata_store",
        "object_store",
        "engine",
        "session",
        "transaction",
        "writer_cache",
        "serverless",
    }
)
ALLOWED_METADATA_KEYS = frozenset({"type", "path", "dsn", "pool_size"})
ALLOWED_AUTH_KEYS = frozenset(
    {"method", "bootstrap_role", "bootstrap_password_file", "user", "password"}
)
ALLOWED_ENGINE_KEYS = frozenset(
    {
        "memory_limit",
        "threads",
        "async_threads",
        "temp_directory",
        "max_temp_directory_size",
        "max_streaming_buffer_size",
        "dynamic_library_path",
        "require_library_signature",
        "ai_secret",
        "ai_model",
        "secret_directory",
    }
)
ALLOWED_OBJECT_STORE_KEYS = frozenset(
    {
        "endpoint_url",
        "region",
        "access_key_id",
        "secret_access_key",
        "session_token",
        "path_style_access",
        "allow_http",
    }
)


@dataclass(frozen=True)
class Catalog:
    """One SQL catalog to attach."""

    name: str
    location: str = None
    read_only: bool = True
    catalog_id: int = None


@dataclass(frozen=True)
class ObjectStoreSettings:
    """S3-compatible object store connection settings (AWS S3, TOS, ...)."""

    endpoint_url: str = None
    region: str = None
    access_key_id: str = None
    secret_access_key: str = field(default=None, repr=False)
    session_token: str = field(default=None, repr=False)
    path_style_access: bool = False
    allow_http: bool = False

    def configured(self):
        return any(
            (
                self.endpoint_url,
                self.region,
                self.access_key_id,
                self.secret_access_key,
                self.session_token,
                self.path_style_access,
                self.allow_http,
            )
        )

    def __repr__(self):
        return (
            f"ObjectStoreSettings(endpoint_url={self.endpoint_url!r}, "
            f"region={self.region!r}, access_key_id={self.access_key_id!r}, "
            "secret_access_key=<redacted>, session_token=<redacted>, "
            f"path_style_access={self.path_style_access!r}, allow_http={self.allow_http!r})"
        )


@dataclass(frozen=True)
class ConnectionConfig:
    config_path: str
    metadata_backend: str
    metadata_path: str = None
    metadata_dsn: str = None
    role: str = None
    password: str = field(default=None, repr=False)
    catalogs: tuple = ()
    threads: int = 1
    memory_limit: str = DEFAULT_MEMORY_LIMIT
    temp_directory: str = ""
    grammar_extensions: tuple = ("hyleon",)
    settings: dict = field(default_factory=dict)
    object_store: ObjectStoreSettings = ObjectStoreSettings()

    def __repr__(self):
        catalogs = [catalog.name for catalog in self.catalogs]
        return (
            f"ConnectionConfig(config_path={self.config_path!r}, "
            f"metadata_backend={self.metadata_backend!r}, "
            f"metadata_path={self.metadata_path!r}, metadata_dsn=<redacted>, "
            f"role={self.role!r}, password=<redacted>, "
            f"catalogs={catalogs!r}, threads={self.threads!r}, "
            f"memory_limit={self.memory_limit!r}, "
            f"temp_directory={self.temp_directory!r}, object_store={self.object_store!r})"
        )


def resolve_config_path(path=None):
    """Resolve explicit path, ./hyleon.toml, or the packaged default file."""
    if path is not None:
        location = Path(path).expanduser()
        if not location.is_file():
            raise ConfigurationError(f"configuration file {location} does not exist")
        return location
    local = Path.cwd() / "hyleon.toml"
    if local.is_file():
        return local
    return PACKAGE_CONFIG


def load_config(path=None):
    """Load one Hyleon TOML configuration file."""
    location = resolve_config_path(path)
    if not location.is_file():
        raise ConfigurationError(f"configuration file {location} does not exist")
    if tomllib is None:
        raise ConfigurationError(f"reading {location} needs Python 3.11+ or the tomli package")
    try:
        with location.open("rb") as handle:
            root = tomllib.load(handle)
    except (OSError, ValueError) as error:
        raise ConfigurationError(f"cannot read {location}: {error}") from error
    unknown = sorted(set(root) - TOP_LEVEL_SECTIONS)
    if unknown:
        allowed = ", ".join(sorted(TOP_LEVEL_SECTIONS))
        joined = ", ".join(unknown)
        raise ConfigurationError(
            f"{location}: unknown section(s): {joined} (expected one of: {allowed})"
        )
    return location, root


def _section(root, name, path):
    value = root.get(name)
    if value is None:
        return {}
    if not isinstance(value, dict):
        raise ConfigurationError(f"{path}: {name} has to be a table")
    return value


def _reject_nul(value, label):
    if "\x00" in value:
        raise ConfigurationError(f"{label} must not contain a NUL byte")
    return value


def _check_keys(table, section, allowed, path):
    unknown = sorted(set(table) - allowed)
    if unknown:
        expected = ", ".join(sorted(allowed))
        joined = ", ".join(unknown)
        raise ConfigurationError(
            f"{path}: unknown key(s) in {section}: {joined} (expected one of: {expected})"
        )


def _string(table, key, section, path):
    value = table.get(key)
    if value is None:
        return None
    if not isinstance(value, str):
        raise ConfigurationError(f"{path}: {section}.{key} must be a string")
    return _reject_nul(value, f"{path}: {section}.{key}")


def _boolean(table, key, section, path):
    value = table.get(key)
    if value is None:
        return None
    if not isinstance(value, bool):
        raise ConfigurationError(f"{path}: {section}.{key} must be a boolean")
    return value


def _expand(value):
    return str(Path(value).expanduser()) if value else value


def default_threads():
    """min(available CPUs, 32), never zero."""
    return max(1, min(os.cpu_count() or 1, DEFAULT_THREADS_CAP))


def _parse_threads(value, path):
    if value is None or value == "":
        return default_threads()
    if not isinstance(value, str):
        raise ConfigurationError(f"{path}: engine.threads must be a quoted positive integer")
    try:
        parsed = int(value)
    except ValueError as error:
        raise ConfigurationError(
            f"{path}: engine.threads must be a quoted positive integer"
        ) from error
    if parsed <= 0 or parsed > 4096:
        raise ConfigurationError(
            f"{path}: engine.threads must be a quoted positive integer between 1 and 4096"
        )
    return parsed


def _normalize_backend(value, path):
    if value is None:
        return None
    if not isinstance(value, str):
        raise ConfigurationError(f"{path}: metadata_store.type must be a string")
    aliases = {
        "duckdb": "duckdb",
        "postgres": "postgres",
        "postgresql": "postgres",
        "pg": "postgres",
    }
    backend = aliases.get(value.lower())
    if backend is None:
        raise ConfigurationError(
            f"{path}: unknown metadata_store.type {value!r}; expected duckdb or postgres"
        )
    return backend


def _catalog_from_argument(spec, path):
    if not isinstance(spec, dict):
        raise ConfigurationError(
            f"{path}: catalog entries passed to connect() must be tables with name and location"
        )
    allowed = {"name", "location", "read_only", "ownership", "catalog_id", "type", "endpoint_url"}
    _check_keys(spec, "catalogs", allowed, path)
    name = spec.get("name")
    if not name:
        raise ConfigurationError(f"{path}: catalog entries need a name")
    if not isinstance(name, str):
        raise ConfigurationError(f"{path}: catalog name must be a string")
    _reject_nul(name, f"{path}: catalog name")
    location = spec.get("location")
    if location is not None and not isinstance(location, str):
        raise ConfigurationError(f"{path}: catalog location must be a string")
    if location is not None:
        _reject_nul(location, f"{path}: catalog location")
    read_only = spec.get("read_only")
    if read_only is not None and not isinstance(read_only, bool):
        raise ConfigurationError(f"{path}: catalog read_only must be a boolean")
    if read_only is None and spec.get("ownership") is not None:
        ownership = spec["ownership"]
        if not isinstance(ownership, str):
            raise ConfigurationError(f"{path}: catalog ownership must be a string")
        _reject_nul(ownership, f"{path}: catalog ownership")
        ownership = ownership.lower()
        read_only = ownership in ("read-only", "read_only", "readonly")
    if read_only is None:
        read_only = True
    catalog_id = spec.get("catalog_id")
    if catalog_id is not None and (not isinstance(catalog_id, int) or isinstance(catalog_id, bool)):
        raise ConfigurationError(f"{path}: catalog catalog_id must be an integer")
    return Catalog(
        name=name,
        location=location,
        read_only=bool(read_only),
        catalog_id=catalog_id,
    )


def _resolve_metadata(metadata, path, metadata_backend, metadata_dsn, metadata_path):
    _check_keys(metadata, "metadata_store", ALLOWED_METADATA_KEYS, path)
    if metadata_dsn is not None and not isinstance(metadata_dsn, str):
        raise ConfigurationError("metadata_dsn=... must be a string")
    if metadata_dsn is not None:
        _reject_nul(metadata_dsn, "metadata_dsn")
    if metadata_path is not None and not isinstance(metadata_path, str):
        raise ConfigurationError("metadata_path=... must be a string")
    if metadata_path is not None:
        _reject_nul(metadata_path, "metadata_path")
    explicit_dsn = metadata_dsn is not None
    dsn = metadata_dsn if explicit_dsn else _string(metadata, "dsn", "metadata_store", path)
    raw_backend = (
        metadata_backend
        if metadata_backend is not None
        else _string(metadata, "type", "metadata_store", path)
    )
    backend = _normalize_backend(raw_backend, path)
    if backend is None:
        backend = "postgres" if dsn else "duckdb"
    raw_path = (
        metadata_path
        if metadata_path is not None
        else _string(metadata, "path", "metadata_store", path)
    )
    if explicit_dsn and backend == "duckdb":
        if metadata_backend is not None:
            raise ConfigurationError(
                "metadata_dsn=... cannot be combined with metadata_backend='duckdb'; "
                "the DSN addresses a metadata store"
            )
        backend = "postgres"
    if backend not in METADATA_BACKENDS:
        raise ConfigurationError(
            "metadata_backend must be one of {}, got {!r}".format(
                ", ".join(METADATA_BACKENDS), backend
            )
        )
    if backend == "postgres":
        if not dsn:
            raise ConfigurationError(
                f"{path}: metadata_store type 'postgres' needs metadata_store.dsn or metadata_dsn=..."
            )
        return backend, None, dsn
    resolved_path = _expand(raw_path or DEFAULT_METADATA_PATH)
    return backend, resolved_path, None


def _resolve_object_store(section, path, override):
    _check_keys(section, "object_store", ALLOWED_OBJECT_STORE_KEYS, path)
    values = {}
    for key in ALLOWED_OBJECT_STORE_KEYS:
        if key in ("path_style_access", "allow_http"):
            value = _boolean(section, key, "object_store", path)
            if value is not None:
                values[key] = value
        else:
            value = _string(section, key, "object_store", path)
            if value is not None:
                values[key] = value
    if override is not None:
        if not isinstance(override, dict):
            raise ConfigurationError("object_store=... must be a mapping")
        unknown = sorted(set(override) - ALLOWED_OBJECT_STORE_KEYS)
        if unknown:
            raise ConfigurationError(
                "unknown object_store option(s): {}; allowed: {}".format(
                    ", ".join(unknown), ", ".join(sorted(ALLOWED_OBJECT_STORE_KEYS))
                )
            )
        for key, value in override.items():
            if value is None:
                continue
            if key in ("path_style_access", "allow_http"):
                if not isinstance(value, bool):
                    raise ConfigurationError(f"object_store.{key} must be a boolean")
            elif not isinstance(value, str):
                raise ConfigurationError(f"object_store.{key} must be a string")
            else:
                _reject_nul(value, f"object_store.{key}")
            values[key] = value
    return ObjectStoreSettings(**values)


def resolve_config(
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
    object_store=None,
    role=None,
    password=None,
):
    """Resolve arguments, the Hyleon configuration file, and local defaults."""
    if role is not None and not isinstance(role, str):
        raise ConfigurationError("role must be a string")
    if role is not None:
        _reject_nul(role, "role")
    if password is not None and not isinstance(password, str):
        raise ConfigurationError("password must be a string")
    if password is not None:
        _reject_nul(password, "password")
    if memory_limit is not None and not isinstance(memory_limit, str):
        raise ConfigurationError("memory_limit must be a string")
    if memory_limit is not None:
        _reject_nul(memory_limit, "memory_limit")
    if temp_directory is not None and not isinstance(temp_directory, str):
        raise ConfigurationError("temp_directory must be a string")
    if temp_directory is not None:
        _reject_nul(temp_directory, "temp_directory")
    if settings is not None:
        if not isinstance(settings, Mapping):
            raise ConfigurationError("settings=... must be a mapping")
        for key, value in settings.items():
            if not isinstance(key, str):
                raise ConfigurationError("settings keys must be strings")
            _reject_nul(key, "settings key")
            if not isinstance(value, (str, bool, int, float)):
                raise ConfigurationError(
                    f"settings value for {key!r} must be a string, bool, int or float"
                )
            if isinstance(value, str):
                _reject_nul(value, f"settings value for {key!r}")
    location, root = load_config(config_path)
    path = str(location)

    metadata = _section(root, "metadata_store", path)
    backend, resolved_path, dsn = _resolve_metadata(
        metadata, path, metadata_backend, metadata_dsn, metadata_path
    )

    auth = _section(root, "auth", path)
    _check_keys(auth, "auth", ALLOWED_AUTH_KEYS, path)
    resolved_role = role
    if resolved_role is None:
        resolved_role = (
            _string(auth, "user", "auth", path)
            or _string(auth, "bootstrap_role", "auth", path)
            or DEFAULT_ROLE
        )
    resolved_password = password
    if resolved_password is None:
        resolved_password = _string(auth, "password", "auth", path)
    if resolved_password is None:
        password_file = _string(auth, "bootstrap_password_file", "auth", path)
        if password_file:
            password_path = Path(password_file).expanduser()
            if not password_path.is_file():
                raise ConfigurationError(
                    f"{path}: auth.bootstrap_password_file {password_path} does not exist"
                )
            try:
                resolved_password = password_path.read_text(encoding="utf-8").rstrip("\r\n")
            except OSError as error:
                raise ConfigurationError(
                    f"{path}: cannot read auth.bootstrap_password_file {password_path}: {error}"
                ) from error
            _reject_nul(resolved_password, f"{path}: auth.bootstrap_password_file {password_path}")

    if catalogs is not None:
        if isinstance(catalogs, (str, bytes, bytearray, Mapping)) or not hasattr(
            catalogs, "__iter__"
        ):
            raise ConfigurationError("catalogs=... must be a sequence of tables")
        resolved_catalogs = tuple(_catalog_from_argument(entry, path) for entry in catalogs)
    else:
        resolved_catalogs = ()
    if backend != "postgres" and any(catalog.location is None for catalog in resolved_catalogs):
        missing = next(catalog.name for catalog in resolved_catalogs if catalog.location is None)
        raise ConfigurationError(
            f"catalog {missing!r} attaches a catalog "
            "without a location, which needs the postgres metadata backend so the registry "
            "can resolve it; pass location=... or use the postgres backend"
        )

    engine = _section(root, "engine", path)
    _check_keys(engine, "engine", ALLOWED_ENGINE_KEYS, path)
    if threads is not None:
        try:
            thread_count = int(threads)
        except (TypeError, ValueError) as error:
            raise ConfigurationError(
                f"threads must be a positive integer, got {threads!r}"
            ) from error
        if thread_count <= 0:
            raise ConfigurationError(f"threads must be a positive integer, got {threads!r}")
    else:
        thread_count = _parse_threads(engine.get("threads"), path)

    limit = memory_limit or _string(engine, "memory_limit", "engine", path) or DEFAULT_MEMORY_LIMIT
    temporary = _expand(
        temp_directory
        or _string(engine, "temp_directory", "engine", path)
        or DEFAULT_TEMP_DIRECTORY
    )
    merged_settings = dict(DEFAULT_SETTINGS)
    if settings:
        merged_settings.update(settings)

    storage = _resolve_object_store(_section(root, "object_store", path), path, object_store)

    return ConnectionConfig(
        config_path=path,
        metadata_backend=backend,
        metadata_path=resolved_path,
        metadata_dsn=dsn,
        role=resolved_role,
        password=resolved_password,
        catalogs=resolved_catalogs,
        threads=thread_count,
        memory_limit=str(limit),
        temp_directory=temporary,
        grammar_extensions=("hyleon",),
        settings=merged_settings,
        object_store=storage,
    )
