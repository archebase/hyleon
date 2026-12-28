"""Role authentication and authorization through the embedded library."""

import pytest

import hyleon
from conftest import LOCAL_PASSWORD, LOCAL_ROLE


def _connect(
    tmp_path, library_path, metadata, role=LOCAL_ROLE, password=LOCAL_PASSWORD, catalogs=None
):
    return hyleon.connect(
        profile="local",
        metadata_path=str(metadata),
        temp_directory=str(tmp_path / "tmp"),
        threads=1,
        memory_limit="512MB",
        catalogs=catalogs,
        role=role,
        password=password,
        library_path=library_path,
    )


def test_missing_role_or_password_is_rejected(tmp_path, monkeypatch):
    monkeypatch.delenv("HYLEON_PASSWORD", raising=False)
    monkeypatch.delenv("HYLEON_ROLE", raising=False)
    metadata = tmp_path / "metadata.duckdb"
    with pytest.raises(hyleon.ConfigurationError, match="password"):
        hyleon.connect(
            profile="local",
            metadata_path=str(metadata),
            temp_directory=str(tmp_path / "tmp"),
        )
    with pytest.raises(hyleon.ConfigurationError, match="role"):
        hyleon.connect(
            profile="local",
            metadata_path=str(metadata),
            temp_directory=str(tmp_path / "tmp"),
            role="",
            password="secret",
        )


def test_first_connect_bootstraps_superuser_and_session_identity(tmp_path, library_path):
    connection = _connect(tmp_path, library_path, tmp_path / "metadata.duckdb")
    try:
        assert connection.role == LOCAL_ROLE
        row = connection.sql(
            "SELECT current_user() AS current_user, current_role() AS current_role, "
            "session_user() AS session_user"
        ).to_pylist()
        assert row == [
            {
                "current_user": LOCAL_ROLE,
                "current_role": LOCAL_ROLE,
                "session_user": LOCAL_ROLE,
            }
        ]
    finally:
        connection.close()


def test_wrong_password_and_unknown_role_are_rejected(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    first = _connect(tmp_path, library_path, metadata)
    first.close()

    with pytest.raises(hyleon.OperationalError, match="28P01|password") as wrong_password:
        _connect(tmp_path, library_path, metadata, password="not-the-password")
    assert "password" in str(wrong_password.value)

    with pytest.raises(hyleon.OperationalError, match="28000|role") as unknown_role:
        _connect(tmp_path, library_path, metadata, role="nobody")
    assert "nobody" in str(unknown_role.value)


def test_login_without_a_password_verifier_or_without_login_is_rejected(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    first = _connect(tmp_path, library_path, metadata)
    try:
        first.sql("CREATE ROLE nologin_group")
        first.sql("CREATE ROLE login_user WITH LOGIN PASSWORD 'login-secret'")
    finally:
        first.close()

    with pytest.raises(hyleon.OperationalError, match="not allowed to log in|28000"):
        _connect(tmp_path, library_path, metadata, role="nologin_group", password="anything")
    with pytest.raises(hyleon.OperationalError, match="28P01|password"):
        _connect(tmp_path, library_path, metadata, role="login_user", password="wrong")


def test_role_inheritance_grant_isolation_and_revoke(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    lake = tmp_path / "lake"
    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql(f"CREATE DATABASE IF NOT EXISTS exp LOCATION '{lake}'")
        superuser.sql("USE exp")
        superuser.sql("CREATE SCHEMA s")
        superuser.sql("CREATE TABLE s.msg (id BIGINT, note VARCHAR)")
        superuser.sql("INSERT INTO exp.s.msg VALUES (1, 'secret')")
        superuser.sql("CREATE TABLE s.private (id BIGINT)")
        superuser.sql("INSERT INTO exp.s.private VALUES (9)")
        superuser.sql("CREATE ROLE analyst WITH LOGIN PASSWORD 'analyst-secret'")
        superuser.sql("CREATE ROLE reader WITH LOGIN PASSWORD 'reader-secret'")
        superuser.sql("GRANT analyst TO reader")
        superuser.sql("GRANT SELECT ON TABLE exp.s.msg TO analyst")
    finally:
        superuser.close()

    reader = _connect(
        tmp_path,
        library_path,
        metadata,
        role="reader",
        password="reader-secret",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": False}],
    )
    try:
        assert reader.sql("SELECT id FROM exp.s.msg").to_pylist() == [{"id": 1}]
        with pytest.raises(hyleon.PermissionException):
            reader.sql("INSERT INTO exp.s.msg VALUES (2, 'x')")
        with pytest.raises(hyleon.PermissionException):
            reader.sql("SELECT id FROM exp.s.private")
        with pytest.raises(hyleon.PermissionException):
            reader.sql("EXPLAIN SELECT id FROM exp.s.private")
        with pytest.raises(hyleon.PermissionException):
            reader.sql("SELECT id FROM exp.s.private WHERE id = ?", [9])
    finally:
        reader.close()

    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql("REVOKE SELECT ON TABLE exp.s.msg FROM analyst")
    finally:
        superuser.close()

    reader = _connect(
        tmp_path,
        library_path,
        metadata,
        role="reader",
        password="reader-secret",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": False}],
    )
    try:
        with pytest.raises(hyleon.PermissionException):
            reader.sql("SELECT id FROM exp.s.msg")
    finally:
        reader.close()


def test_ordinary_role_cannot_change_deployment_settings_or_attach(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    lake = tmp_path / "lake"
    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql(f"CREATE DATABASE IF NOT EXISTS exp LOCATION '{lake}'")
        superuser.sql("CREATE ROLE plain WITH LOGIN PASSWORD 'plain-secret'")
    finally:
        superuser.close()

    plain = _connect(tmp_path, library_path, metadata, role="plain", password="plain-secret")
    try:
        with pytest.raises(hyleon.PermissionException):
            plain.sql("SET GLOBAL hyleon_metadata_backend = 'duckdb'")
        with pytest.raises(hyleon.PermissionException):
            plain.sql(f"ATTACH '{lake}' AS stolen (TYPE LANCE, READ_ONLY true)")
        with pytest.raises(hyleon.PermissionException):
            plain.sql("CREATE ROLE sneaky WITH LOGIN PASSWORD 'sneaky-secret'")
    finally:
        plain.close()


def test_role_membership_cycles_and_duplicate_roles_are_refused(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql("CREATE ROLE a")
        superuser.sql("CREATE ROLE b")
        superuser.sql("GRANT a TO b")
        with pytest.raises(hyleon.HyleonError):
            superuser.sql("GRANT b TO a")
        with pytest.raises(hyleon.HyleonError, match="already exists"):
            superuser.sql("CREATE ROLE a")
    finally:
        superuser.close()


def test_truncate_uses_truncate_instead_of_delete(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    lake = tmp_path / "lake"
    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql(f"CREATE DATABASE IF NOT EXISTS exp LOCATION '{lake}'")
        superuser.sql("USE exp")
        superuser.sql("CREATE SCHEMA s")
        superuser.sql("CREATE TABLE s.t (id BIGINT)")
        superuser.sql("INSERT INTO exp.s.t VALUES (1), (2)")
        superuser.sql("CREATE ROLE truncator WITH LOGIN PASSWORD 'truncate-secret'")
        superuser.sql("GRANT DELETE ON TABLE exp.s.t TO truncator")
        superuser.sql("GRANT SELECT ON TABLE exp.s.t TO truncator")
    finally:
        superuser.close()

    truncator = _connect(
        tmp_path,
        library_path,
        metadata,
        role="truncator",
        password="truncate-secret",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": False}],
    )
    try:
        with pytest.raises(hyleon.PermissionException):
            truncator.sql("TRUNCATE TABLE exp.s.t")
        assert truncator.sql("SELECT count(*) AS n FROM exp.s.t").to_pylist() == [{"n": 2}]
    finally:
        truncator.close()

    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql("REVOKE DELETE ON TABLE exp.s.t FROM truncator")
        superuser.sql("GRANT TRUNCATE ON TABLE exp.s.t TO truncator")
    finally:
        superuser.close()

    truncator = _connect(
        tmp_path,
        library_path,
        metadata,
        role="truncator",
        password="truncate-secret",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": False}],
    )
    try:
        with pytest.raises(hyleon.PermissionException):
            truncator.sql("DELETE FROM exp.s.t")
        truncator.sql("TRUNCATE TABLE exp.s.t")
        assert truncator.sql("SELECT count(*) AS n FROM exp.s.t").to_pylist() == [{"n": 0}]
    finally:
        truncator.close()
