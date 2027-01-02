"""Hyleon TOML configuration loading, overrides and object storage secrets."""

import pytest
from hyleon._config import ObjectStoreSettings, resolve_config
from hyleon._connection import _object_store_secret_statements, _setup_statements
from hyleon._errors import ConfigurationError

DSN = "postgresql://metadata@example.invalid:5432/metadata"
ENDPOINT = "https://s3.example.com"
CONFIG_TOML = """
[metadata_store]
type = "postgres"
dsn = "postgresql://metadata@example.invalid:5432/metadata"

[auth]
user = "local_role"
password = "local_password"

[engine]
threads = "4"
memory_limit = "2GB"
temp_directory = "/tmp/hyleon-test-tmp"

[object_store]
endpoint_url = "https://s3.example.com"
region = "us-east-1"
access_key_id = "AK"
secret_access_key = "SK"
path_style_access = true
"""


@pytest.fixture
def config_path(tmp_path):
    path = tmp_path / "hyleon.toml"
    path.write_text(CONFIG_TOML, encoding="utf-8")
    return str(path)


def test_default_config_comes_from_packaged_hyleon_toml():
    config = resolve_config()
    assert config.metadata_backend == "duckdb"
    assert config.metadata_path.endswith("metadata.duckdb")
    assert config.metadata_dsn is None
    assert config.role == "hyleon"
    assert config.password is None
    assert config.catalogs == ()
    assert 1 <= config.threads <= 32
    assert config.memory_limit == "8GB"
    assert config.temp_directory.endswith("hyleon/tmp")
    assert config.grammar_extensions == ("hyleon",)
    assert config.settings.get("allow_community_extensions") is False
    assert config.object_store == ObjectStoreSettings()


def test_hyleon_config_file_supplies_both_data_planes(config_path):
    config = resolve_config(config_path)
    assert config.metadata_backend == "postgres"
    assert config.metadata_dsn == DSN
    assert config.metadata_path is None
    assert config.role == "local_role"
    assert config.password == "local_password"
    assert config.threads == 4
    assert config.memory_limit == "2GB"
    assert config.temp_directory == "/tmp/hyleon-test-tmp"
    assert config.catalogs == ()
    assert config.object_store.endpoint_url == ENDPOINT
    assert config.object_store.region == "us-east-1"
    assert config.object_store.access_key_id == "AK"
    assert config.object_store.secret_access_key == "SK"
    assert config.object_store.path_style_access is True


def test_config_prefers_cwd_hyleon_toml(tmp_path, monkeypatch):
    (tmp_path / "hyleon.toml").write_text(
        '[metadata_store]\ntype = "duckdb"\npath = "/tmp/cwd.duckdb"\n',
        encoding="utf-8",
    )
    monkeypatch.chdir(tmp_path)
    config = resolve_config()
    assert config.metadata_path == "/tmp/cwd.duckdb"


def test_missing_config_file_fails_fast(tmp_path):
    missing = tmp_path / "missing.toml"
    with pytest.raises(ConfigurationError, match="does not exist"):
        resolve_config(str(missing))


def test_unknown_section_and_key_are_rejected(tmp_path, config_path):
    bad_section = tmp_path / "bad-section.toml"
    bad_section.write_text('[profiles.local]\nrole = "x"\n', encoding="utf-8")
    with pytest.raises(ConfigurationError, match="unknown section"):
        resolve_config(str(bad_section))
    bad_key = tmp_path / "bad-key.toml"
    bad_key.write_text("[metadata_store]\negg = 1\n", encoding="utf-8")
    with pytest.raises(ConfigurationError, match="unknown key"):
        resolve_config(str(bad_key))
    catalog_section = tmp_path / "catalog.toml"
    catalog_section.write_text(
        '[[catalog]]\nname = "analytics"\nlocation = "/tmp/lake"\n', encoding="utf-8"
    )
    with pytest.raises(ConfigurationError, match="unknown section"):
        resolve_config(str(catalog_section))


def test_explicit_arguments_override_config_file(tmp_path, config_path):
    config = resolve_config(
        config_path,
        metadata_backend="duckdb",
        metadata_path=str(tmp_path / "meta.duckdb"),
        catalogs=[],
        threads=3,
        memory_limit="2GB",
        object_store={"region": "eu-west-1"},
        role="cli_role",
        password="cli_password",
    )
    assert config.metadata_backend == "duckdb"
    assert config.metadata_path == str(tmp_path / "meta.duckdb")
    assert config.metadata_dsn is None
    assert config.catalogs == ()
    assert config.threads == 3
    assert config.memory_limit == "2GB"
    assert config.object_store.region == "eu-west-1"
    assert config.object_store.endpoint_url == ENDPOINT
    assert config.role == "cli_role"
    assert config.password == "cli_password"


def test_invalid_thread_count_is_rejected():
    with pytest.raises(ConfigurationError):
        resolve_config(threads=0)


def test_unquoted_threads_are_rejected(tmp_path):
    path = tmp_path / "hyleon.toml"
    path.write_text("[engine]\nthreads = 4\n", encoding="utf-8")
    with pytest.raises(ConfigurationError, match="quoted positive integer"):
        resolve_config(str(path))


def test_unknown_object_store_option_is_rejected():
    with pytest.raises(ConfigurationError, match="unknown object_store option"):
        resolve_config(object_store={"bucket": "x"})


@pytest.mark.parametrize(
    ("option", "value", "match"),
    [
        ("path_style_access", "false", "object_store.path_style_access must be a boolean"),
        ("allow_http", "false", "object_store.allow_http must be a boolean"),
        ("region", 1, "object_store.region must be a string"),
    ],
)
def test_object_store_override_types_are_validated(option, value, match):
    with pytest.raises(ConfigurationError, match=match):
        resolve_config(object_store={option: value})


@pytest.mark.parametrize(
    ("entry", "match"),
    [
        ({"name": 7}, "catalog name must be a string"),
        ({"name": "analytics", "location": 7}, "catalog location must be a string"),
        (
            {"name": "analytics", "read_only": "false"},
            "catalog read_only must be a boolean",
        ),
        (
            {"name": "analytics", "ownership": 7},
            "catalog ownership must be a string",
        ),
        (
            {"name": "analytics", "catalog_id": "1"},
            "catalog catalog_id must be an integer",
        ),
        (
            {"name": "analytics", "catalog_id": True},
            "catalog catalog_id must be an integer",
        ),
    ],
)
def test_catalog_override_types_are_validated(config_path, entry, match):
    with pytest.raises(ConfigurationError, match=match):
        resolve_config(config_path, catalogs=[entry])


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"metadata_path": 7}, "metadata_path=... must be a string"),
        ({"metadata_dsn": 7}, "metadata_dsn=... must be a string"),
        ({"role": 7}, "role must be a string"),
        ({"password": 7}, "password must be a string"),
        ({"memory_limit": 7}, "memory_limit must be a string"),
        ({"temp_directory": 7}, "temp_directory must be a string"),
        ({"settings": []}, "settings=... must be a mapping"),
        ({"settings": {1: "x"}}, "settings keys must be strings"),
        ({"settings": {"x": []}}, "settings value for 'x' must be a string"),
    ],
)
def test_explicit_scalar_override_types_are_validated(kwargs, match):
    with pytest.raises(ConfigurationError, match=match):
        resolve_config(**kwargs)


@pytest.mark.parametrize("catalogs", ["analytics", 123, {"name": "analytics"}])
def test_catalogs_override_must_be_a_sequence(catalogs):
    with pytest.raises(ConfigurationError, match="catalogs=... must be a sequence"):
        resolve_config(catalogs=catalogs)


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"metadata_path": "/tmp/a\x00b"}, "metadata_path must not contain a NUL byte"),
        ({"metadata_dsn": "dsn\x00tail"}, "metadata_dsn must not contain a NUL byte"),
        ({"role": "role\x00tail"}, "role must not contain a NUL byte"),
        ({"password": "pw\x00tail"}, "password must not contain a NUL byte"),
        ({"memory_limit": "1GB\x00"}, "memory_limit must not contain a NUL byte"),
        ({"temp_directory": "/tmp/a\x00b"}, "temp_directory must not contain a NUL byte"),
        ({"settings": {"k\x00": "v"}}, "settings key must not contain a NUL byte"),
        ({"settings": {"k": "v\x00"}}, "settings value for 'k' must not contain a NUL byte"),
        (
            {"object_store": {"region": "us\x00-east-1"}},
            "object_store.region must not contain a NUL byte",
        ),
        (
            {"catalogs": [{"name": "a\x00b", "location": "/tmp/lake"}]},
            "catalog name must not contain a NUL byte",
        ),
        (
            {"catalogs": [{"name": "a", "location": "/tmp/a\x00b"}]},
            "catalog location must not contain a NUL byte",
        ),
        (
            {"catalogs": [{"name": "a", "location": "/tmp/lake", "ownership": "read\x00only"}]},
            "catalog ownership must not contain a NUL byte",
        ),
    ],
)
def test_nul_bytes_in_overrides_are_rejected(kwargs, match):
    with pytest.raises(ConfigurationError, match=match):
        resolve_config(**kwargs)


def test_nul_bytes_in_password_file_are_rejected(tmp_path):
    password_file = tmp_path / "password.bin"
    password_file.write_bytes(b"pass\x00word\n")
    path = tmp_path / "hyleon.toml"
    path.write_text(
        f'[auth]\nuser = "role"\nbootstrap_password_file = "{password_file}"\n',
        encoding="utf-8",
    )
    with pytest.raises(ConfigurationError, match="must not contain a NUL byte"):
        resolve_config(str(path))


def test_config_repr_redacts_dsn_password_and_credentials(config_path):
    config = resolve_config(config_path)
    text = repr(config)
    assert DSN not in text
    assert "local_password" not in text
    assert "SK" not in text
    assert "redacted" in text


def test_password_file_supplies_the_password(tmp_path):
    password_file = tmp_path / "password.txt"
    password_file.write_text("file-password\n", encoding="utf-8")
    path = tmp_path / "hyleon.toml"
    path.write_text(
        f'[auth]\nuser = "role"\nbootstrap_password_file = "{password_file}"\n',
        encoding="utf-8",
    )
    config = resolve_config(str(path))
    assert config.role == "role"
    assert config.password == "file-password"


def test_catalog_entry_may_omit_the_location(config_path):
    config = resolve_config(config_path, catalogs=[{"name": "analytics"}])
    catalog = config.catalogs[0]
    assert catalog.name == "analytics"
    assert catalog.location is None
    assert catalog.catalog_id is None


def test_catalog_entry_needs_a_name(config_path):
    with pytest.raises(ConfigurationError, match="need a name"):
        resolve_config(config_path, catalogs=[{"location": "s3://bucket/catalog"}])


def test_location_less_catalog_needs_the_postgres_backend():
    with pytest.raises(ConfigurationError, match="postgres"):
        resolve_config(catalogs=[{"name": "analytics"}])


def test_explicit_dsn_selects_the_postgres_backend():
    config = resolve_config(metadata_dsn=DSN, catalogs=[{"name": "analytics"}])
    assert config.metadata_backend == "postgres"
    assert config.metadata_dsn == DSN
    assert config.metadata_path is None
    assert config.catalogs[0].location is None


def test_dsn_with_an_explicit_duckdb_backend_is_rejected():
    with pytest.raises(ConfigurationError, match="cannot be combined"):
        resolve_config(metadata_backend="duckdb", metadata_dsn=DSN)


def test_object_store_secret_statement_uses_standard_options():
    statements = _object_store_secret_statements(
        ObjectStoreSettings(
            endpoint_url=ENDPOINT,
            region="us-east-1",
            access_key_id="AK",
            secret_access_key="SK",
            path_style_access=True,
        )
    )
    statement = statements[0]
    assert "TYPE lance, PROVIDER config" in statement
    assert "access_key_id 'AK'" in statement
    assert "secret_access_key 'SK'" in statement
    assert "endpoint 'https://s3.example.com'" in statement
    assert "region 'us-east-1'" in statement
    assert "virtual_hosted_style_request 'false'" in statement
    s3_statement = statements[1]
    assert "TYPE s3" in s3_statement
    assert "KEY_ID 'AK'" in s3_statement
    assert "URL_STYLE 'path'" in s3_statement


def test_setup_statements_include_object_store_secret(config_path):
    config = resolve_config(config_path)
    statements = _setup_statements(config)
    assert any("CREATE OR REPLACE SECRET hyleon_object_store" in item for item in statements)
