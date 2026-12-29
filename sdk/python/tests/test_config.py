"""Hyleon TOML configuration loading, overrides and object storage secrets."""

import pytest
from hyleon._config import ObjectStorageSettings, resolve_config
from hyleon._connection import _object_storage_secret_statements, _setup_statements
from hyleon._errors import ConfigurationError

DSN = "postgresql://metadata@example.invalid:5432/metadata"
ENDPOINT = "https://s3.example.com"
CONFIG_TOML = """
[metadata]
backend = "postgres"
dsn = "postgresql://metadata@example.invalid:5432/metadata"

[auth]
user = "local_role"
password = "local_password"

[engine]
threads = "4"
memory_limit = "2GB"
temp_directory = "/tmp/hyleon-test-tmp"

[object_storage]
endpoint_url = "https://s3.example.com"
region = "us-east-1"
access_key_id = "AK"
secret_access_key = "SK"
path_style_access = true

[[catalog]]
name = "analytics"
ownership = "read-only"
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
    assert config.grammar_extensions == ("physical_ai",)
    assert config.settings.get("allow_community_extensions") is False
    assert config.object_storage == ObjectStorageSettings()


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
    assert [catalog.name for catalog in config.catalogs] == ["analytics"]
    assert config.catalogs[0].location is None
    assert config.catalogs[0].read_only is True
    assert config.object_storage.endpoint_url == ENDPOINT
    assert config.object_storage.region == "us-east-1"
    assert config.object_storage.access_key_id == "AK"
    assert config.object_storage.secret_access_key == "SK"
    assert config.object_storage.path_style_access is True


def test_config_prefers_cwd_hyleon_toml(tmp_path, monkeypatch):
    (tmp_path / "hyleon.toml").write_text(
        "[metadata]\nbackend = \"duckdb\"\npath = \"/tmp/cwd.duckdb\"\n",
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
    bad_section.write_text("[profiles.local]\nrole = \"x\"\n", encoding="utf-8")
    with pytest.raises(ConfigurationError, match="unknown section"):
        resolve_config(str(bad_section))
    bad_key = tmp_path / "bad-key.toml"
    bad_key.write_text("[metadata]\negg = 1\n", encoding="utf-8")
    with pytest.raises(ConfigurationError, match="unknown key"):
        resolve_config(str(bad_key))


def test_explicit_arguments_override_config_file(tmp_path, config_path):
    config = resolve_config(
        config_path,
        metadata_backend="duckdb",
        metadata_path=str(tmp_path / "meta.duckdb"),
        catalogs=[],
        threads=3,
        memory_limit="2GB",
        object_storage={"region": "eu-west-1"},
        role="cli_role",
        password="cli_password",
    )
    assert config.metadata_backend == "duckdb"
    assert config.metadata_path == str(tmp_path / "meta.duckdb")
    assert config.metadata_dsn is None
    assert config.catalogs == ()
    assert config.threads == 3
    assert config.memory_limit == "2GB"
    assert config.object_storage.region == "eu-west-1"
    assert config.object_storage.endpoint_url == ENDPOINT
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


def test_unknown_object_storage_option_is_rejected():
    with pytest.raises(ConfigurationError, match="unknown object_storage option"):
        resolve_config(object_storage={"bucket": "x"})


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


def test_object_storage_secret_statement_uses_standard_options():
    statements = _object_storage_secret_statements(
        ObjectStorageSettings(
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


def test_setup_statements_include_object_storage_secret(config_path):
    config = resolve_config(config_path)
    statements = _setup_statements(config)
    assert any("CREATE OR REPLACE SECRET hyleon_object_storage" in item for item in statements)
