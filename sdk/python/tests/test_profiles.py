"""Profile resolution and environment handling."""

import pytest
from hyleon._errors import ConfigurationError
from hyleon._profiles import (
    S3Settings,
    apply_s3_environment,
    default_threads,
    resolve_config,
)

import hyleon

DSN = "postgresql://metadata@example.invalid:5432/metadata"
ENDPOINT = "s3.example.com"
PROFILE_TOML = """
[profiles.local]
metadata_backend = "duckdb"
metadata_path = "~/.cache/hyleon/metadata.duckdb"
role = "local_role"
password_env = "LOCAL_PASSWORD"
catalogs = []

[profiles.prod]
metadata_backend = "postgres"
metadata_dsn_env = ["HYLEON_METADATA_DSN"]
catalogs = [{ name = "analytics", read_only = true }]

[profiles.prod.s3]
region = "us-east-1"
endpoint = "s3.example.com"
virtual_hosted_style_request = true
"""


@pytest.fixture
def profiles_path(tmp_path):
    path = tmp_path / "profiles.toml"
    path.write_text(PROFILE_TOML, encoding="utf-8")
    return str(path)


def test_local_profile_defaults():
    config = resolve_config("local", environ={})
    assert config.profile == "local"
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


def test_custom_profile_uses_dsn_from_environment(profiles_path):
    config = resolve_config(
        "prod", profiles_path=profiles_path, environ={"HYLEON_METADATA_DSN": DSN}
    )
    assert config.metadata_backend == "postgres"
    assert config.metadata_dsn == DSN
    assert config.metadata_path is None
    assert [catalog.name for catalog in config.catalogs] == ["analytics"]
    catalog = config.catalogs[0]
    assert catalog.location is None
    assert catalog.catalog_id is None
    assert catalog.read_only is True
    assert config.s3.region == "us-east-1"
    assert config.s3.endpoint == ENDPOINT
    assert config.s3.virtual_hosted_style_request is True


def test_custom_profile_without_dsn_fails_fast(profiles_path):
    with pytest.raises(hyleon.ConfigurationError) as caught:
        resolve_config("prod", profiles_path=profiles_path, environ={})
    assert "HYLEON_METADATA_DSN" in str(caught.value)
    assert "local" in str(caught.value)


def test_unknown_profile_lists_available_profiles():
    with pytest.raises(hyleon.ConfigurationError) as caught:
        resolve_config("nope", environ={})
    assert "unknown profile" in str(caught.value)
    assert "local" in str(caught.value)


def test_explicit_arguments_override_profile(tmp_path, profiles_path):
    config = resolve_config(
        "prod",
        profiles_path=profiles_path,
        metadata_backend="duckdb",
        metadata_path=str(tmp_path / "meta.duckdb"),
        catalogs=[],
        threads=3,
        memory_limit="2GB",
        s3={"region": "eu-west-1"},
        environ={"HYLEON_METADATA_DSN": DSN},
    )
    assert config.metadata_backend == "duckdb"
    assert config.metadata_path == str(tmp_path / "meta.duckdb")
    assert config.metadata_dsn is None
    assert config.catalogs == ()
    assert config.threads == 3
    assert config.memory_limit == "2GB"
    assert config.s3.region == "eu-west-1"
    assert config.s3.endpoint == ENDPOINT


def test_environment_selects_default_profile(profiles_path):
    config = resolve_config(
        None,
        profiles_path=profiles_path,
        environ={"HYLEON_SDK_PROFILE": "prod", "HYLEON_METADATA_DSN": DSN},
    )
    assert config.profile == "prod"


def test_invalid_thread_count_is_rejected():
    with pytest.raises(hyleon.ConfigurationError):
        resolve_config("local", threads=0, environ={})


def test_unknown_s3_option_is_rejected():
    with pytest.raises(hyleon.ConfigurationError) as caught:
        resolve_config("local", s3={"bucket": "x"}, environ={})
    assert "unknown s3 option" in str(caught.value)


def test_default_threads_stays_within_cap():
    assert 1 <= default_threads() <= 32


def test_s3_environment_does_not_overwrite_existing_values():
    environment = {"AWS_REGION": "eu-west-1"}
    applied = apply_s3_environment(
        S3Settings(
            region="us-east-1",
            endpoint=ENDPOINT,
            virtual_hosted_style_request=True,
            access_key_id="AK",
            secret_access_key="SK",
        ),
        environ=environment,
    )
    assert environment["AWS_REGION"] == "eu-west-1"
    assert environment["AWS_ENDPOINT_URL"] == ENDPOINT
    assert environment["AWS_VIRTUAL_HOSTED_STYLE_REQUEST"] == "true"
    assert environment["AWS_ACCESS_KEY_ID"] == "AK"
    assert "AWS_REGION" not in applied
    assert "AWS_ENDPOINT_URL" in applied


def test_config_repr_redacts_dsn_and_credentials(profiles_path):
    config = resolve_config(
        "prod", profiles_path=profiles_path, environ={"HYLEON_METADATA_DSN": DSN}
    )
    text = repr(config)
    assert DSN not in text
    assert "redacted" in text


def test_explicit_role_and_password_override_profile_and_environment(profiles_path):
    config = resolve_config(
        "local",
        profiles_path=profiles_path,
        environ={"HYLEON_ROLE": "env_role", "LOCAL_PASSWORD": "env_password"},
        role="cli_role",
        password="cli_password",
    )
    assert config.role == "cli_role"
    assert config.password == "cli_password"
    assert "cli_password" not in repr(config)


def test_profile_password_env_supplies_the_password(profiles_path):
    config = resolve_config(
        "local", profiles_path=profiles_path, environ={"LOCAL_PASSWORD": "profile_env_password"}
    )
    assert config.role == "local_role"
    assert config.password == "profile_env_password"


def test_role_environment_overrides_profile_role(profiles_path):
    config = resolve_config(
        "local",
        profiles_path=profiles_path,
        environ={"HYLEON_ROLE": "env_role", "LOCAL_PASSWORD": "from_env"},
    )
    assert config.role == "env_role"
    assert config.password == "from_env"


def test_catalog_entry_may_omit_the_location(profiles_path):
    config = resolve_config(
        "prod",
        profiles_path=profiles_path,
        environ={"HYLEON_METADATA_DSN": DSN},
        catalogs=[{"name": "analytics"}],
    )
    catalog = config.catalogs[0]
    assert catalog.name == "analytics"
    assert catalog.location is None
    assert catalog.catalog_id is None


def test_catalog_entry_needs_a_name(profiles_path):
    with pytest.raises(ConfigurationError, match="need a name"):
        resolve_config(
            "prod",
            profiles_path=profiles_path,
            environ={"HYLEON_METADATA_DSN": DSN},
            catalogs=[{"location": "s3://bucket/catalog"}],
        )


def test_location_less_catalog_needs_the_postgres_backend():
    with pytest.raises(ConfigurationError, match="postgres"):
        resolve_config("local", environ={}, catalogs=[{"name": "analytics"}])


def test_explicit_dsn_selects_the_postgres_backend():
    config = resolve_config(
        "local",
        environ={},
        metadata_dsn=DSN,
        catalogs=[{"name": "analytics"}],
    )
    assert config.metadata_backend == "postgres"
    assert config.metadata_dsn == DSN
    assert config.metadata_path is None
    assert config.catalogs[0].location is None


def test_dsn_with_an_explicit_duckdb_backend_is_rejected():
    with pytest.raises(ConfigurationError, match="cannot be combined"):
        resolve_config(
            "local",
            environ={},
            metadata_backend="duckdb",
            metadata_dsn=DSN,
        )
