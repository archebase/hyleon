"""Profile and option resolution for hyleon.

Precedence for every setting: explicit argument, environment variable,
profile file. The profile file ships inside the package and can be replaced
through HYLEON_PROFILES.
"""

from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path

from ._errors import ConfigurationError

try:
    import tomllib
except ImportError:  # Python 3.9 and 3.10
    try:
        import tomli as tomllib
    except ImportError:  # pragma: no cover - requires a broken install
        tomllib = None

PACKAGE_PROFILES = Path(__file__).with_name("profiles.toml")
PROFILES_ENV = "HYLEON_PROFILES"
PROFILE_ENV = "HYLEON_SDK_PROFILE"
DEFAULT_PROFILE = "local"
DEFAULT_MEMORY_LIMIT = "8GB"
DEFAULT_THREADS_CAP = 32
METADATA_BACKENDS = ("duckdb", "postgres")


@dataclass(frozen=True)
class Catalog:
    """One catalog to attach.

    A catalog is either attached by location (the Lance directory namespace) or,
    when the metadata backend is postgres, resolved from the metadata store by
    name. The registry form also carries the catalog id, which is what makes the
    engine read table metadata (names, snapshots, statistics) from the catalog
    server instead of the directory listing.
    """

    name: str
    location: str = None
    read_only: bool = True
    catalog_id: int = None


@dataclass(frozen=True)
class S3Settings:
    region: str = None
    endpoint: str = None
    virtual_hosted_style_request: bool = None
    access_key_id: str = None
    secret_access_key: str = None
    session_token: str = None


@dataclass(frozen=True)
class ConnectionConfig:
    profile: str
    metadata_backend: str
    metadata_path: str = None
    metadata_dsn: str = None
    role: str = None
    password: str = field(default=None, repr=False)
    catalogs: tuple = ()
    threads: int = 1
    memory_limit: str = DEFAULT_MEMORY_LIMIT
    temp_directory: str = ""
    grammar_extensions: tuple = ("physical_ai",)
    settings: dict = field(default_factory=dict)
    s3: S3Settings = S3Settings()

    def __repr__(self):
        catalogs = [catalog.name for catalog in self.catalogs]
        return (
            f"ConnectionConfig(profile={self.profile!r}, "
            f"metadata_backend={self.metadata_backend!r}, "
            f"metadata_path={self.metadata_path!r}, metadata_dsn=<redacted>, "
            f"role={self.role!r}, password=<redacted>, "
            f"catalogs={catalogs!r}, threads={self.threads!r}, "
            f"memory_limit={self.memory_limit!r}, "
            f"temp_directory={self.temp_directory!r}, s3={self.s3!r})"
        )


def load_profiles(path=None):
    """Load the profile file as a mapping."""
    location = Path(path or os.environ.get(PROFILES_ENV) or PACKAGE_PROFILES).expanduser()
    if not location.is_file():
        raise ConfigurationError(
            f"profile file {location} does not exist; set HYLEON_PROFILES to a readable "
            "profiles.toml"
        )
    if tomllib is None:
        raise ConfigurationError(f"reading {location} needs Python 3.11+ or the tomli package")
    try:
        with location.open("rb") as handle:
            return tomllib.load(handle)
    except (OSError, ValueError) as error:
        raise ConfigurationError(f"cannot read {location}: {error}") from error


def default_threads():
    """min(available CPUs, 32), never zero."""
    return max(1, min(os.cpu_count() or 1, DEFAULT_THREADS_CAP))


def default_temp_directory():
    return str(Path.home() / ".cache" / "hyleon" / "tmp")


def default_metadata_path():
    return str(Path.home() / ".cache" / "hyleon" / "metadata.duckdb")


def resolve_config(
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
    profiles_path=None,
    environ=None,
    role=None,
    password=None,
):
    """Resolve every option into an immutable ConnectionConfig."""
    environment = os.environ if environ is None else environ
    root = load_profiles(profiles_path)
    defaults = root.get("defaults", {})
    sections = root.get("profiles", {})
    name = profile or environment.get(PROFILE_ENV) or DEFAULT_PROFILE
    if name not in sections:
        known = ", ".join(sorted(sections))
        raise ConfigurationError(
            f"unknown profile {name!r}; available profiles: {known}. Set {PROFILE_ENV} or pass "
            "profile=..."
        )
    section = sections[name]

    explicit_dsn = metadata_dsn is not None
    backend = metadata_backend or section.get("metadata_backend")
    dsn = metadata_dsn
    if dsn is None:
        for variable in section.get("metadata_dsn_env", []) or []:
            if environment.get(variable):
                dsn = environment[variable]
                break
    dsn = dsn or section.get("metadata_dsn")
    path = metadata_path or section.get("metadata_path")
    if backend is None:
        backend = "postgres" if dsn else "duckdb"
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
            variables = ", ".join(section.get("metadata_dsn_env", []) or [])
            raise ConfigurationError(
                "profile {!r} uses the postgres metadata backend but no DSN is "
                "available; set {} (or pass metadata_dsn=...). Use "
                "connect(profile='local') for the local metadata file.".format(
                    name, variables or "HYLEON_METADATA_DSN"
                )
            )
        path = None
    else:
        path = _expand(path or defaults.get("metadata_path") or default_metadata_path())
        dsn = None

    catalog_specs = catalogs if catalogs is not None else section.get("catalogs", [])
    resolved_catalogs = tuple(_catalog(catalog, name) for catalog in catalog_specs)
    if backend != "postgres" and any(catalog.location is None for catalog in resolved_catalogs):
        raise ConfigurationError(
            f"profile {name!r} attaches a catalog without a location, which needs the postgres "
            "metadata backend so the registry can resolve it; pass location=... or use the "
            "postgres backend"
        )

    if threads is not None:
        thread_count = int(threads)
        if thread_count <= 0:
            raise ConfigurationError(f"threads must be a positive integer, got {thread_count}")
    else:
        thread_count = int(defaults.get("threads") or 0)
        if thread_count <= 0:
            thread_count = default_threads()

    limit = memory_limit or defaults.get("memory_limit") or DEFAULT_MEMORY_LIMIT
    temporary = _expand(
        temp_directory or defaults.get("temp_directory") or default_temp_directory()
    )

    merged_settings = dict(defaults.get("settings", {}))
    if settings:
        merged_settings.update(settings)

    s3_settings = _merge_s3(section.get("s3", {}), s3 or {})

    if role is not None:
        resolved_role = role
    else:
        resolved_role = (
            environment.get("HYLEON_ROLE") or section.get("role") or defaults.get("role")
        )
    if password is not None:
        resolved_password = password
    else:
        names = section.get("password_env", defaults.get("password_env"))
        if isinstance(names, str):
            names = [names]
        if not names:
            names = ["HYLEON_PASSWORD"]
        resolved_password = None
        for variable in names:
            if environment.get(variable):
                resolved_password = environment[variable]
                break

    return ConnectionConfig(
        profile=name,
        metadata_backend=backend,
        metadata_path=path,
        metadata_dsn=dsn,
        role=resolved_role,
        password=resolved_password,
        catalogs=resolved_catalogs,
        threads=thread_count,
        memory_limit=str(limit),
        temp_directory=temporary,
        grammar_extensions=tuple(defaults.get("grammar_extensions", ["physical_ai"])),
        settings=merged_settings,
        s3=s3_settings,
    )


def apply_s3_environment(s3, environ=None):
    """Populate the AWS_* variables the engine reads, without overwriting values.

    Returns the names that were set. Credential values are never logged.
    """
    environment = os.environ if environ is None else environ
    wanted = []
    if s3.region:
        wanted.append(("AWS_REGION", s3.region))
        wanted.append(("AWS_DEFAULT_REGION", s3.region))
    if s3.endpoint:
        wanted.append(("AWS_ENDPOINT_URL", s3.endpoint))
        wanted.append(("AWS_ENDPOINT", s3.endpoint))
    if s3.virtual_hosted_style_request is not None:
        wanted.append(
            (
                "AWS_VIRTUAL_HOSTED_STYLE_REQUEST",
                "true" if s3.virtual_hosted_style_request else "false",
            )
        )
    if s3.access_key_id:
        wanted.append(("AWS_ACCESS_KEY_ID", s3.access_key_id))
    if s3.secret_access_key:
        wanted.append(("AWS_SECRET_ACCESS_KEY", s3.secret_access_key))
    if s3.session_token:
        wanted.append(("AWS_SESSION_TOKEN", s3.session_token))
    applied = []
    for variable, value in wanted:
        if environment.get(variable):
            continue
        environment[variable] = value
        applied.append(variable)
    return applied


def _catalog(spec, profile_name):
    if isinstance(spec, str):
        raise ConfigurationError(
            f"catalog entries in profile {profile_name!r} must be tables with name and "
            f"location, got the string {spec!r}"
        )
    name = spec.get("name")
    location = spec.get("location")
    if not name:
        raise ConfigurationError(
            f"catalog entries in profile {profile_name!r} need a name, got {spec!r}"
        )
    return Catalog(name=name, location=location, read_only=bool(spec.get("read_only", True)))


def _merge_s3(base, override):
    values = dict(base or {})
    values.update({key: value for key, value in (override or {}).items() if value is not None})
    allowed = {
        "region",
        "endpoint",
        "virtual_hosted_style_request",
        "access_key_id",
        "secret_access_key",
        "session_token",
    }
    unknown = sorted(set(values) - allowed)
    if unknown:
        raise ConfigurationError(
            "unknown s3 option(s): {}; allowed: {}".format(
                ", ".join(unknown), ", ".join(sorted(allowed))
            )
        )
    return S3Settings(**values)


def _expand(value):
    return str(Path(value).expanduser()) if value else value
