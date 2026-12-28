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


def test_embedded_auth_emits_structured_failure_log(capfd, tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    first = _connect(tmp_path, library_path, metadata)
    first.close()
    capfd.readouterr()
    with pytest.raises(hyleon.OperationalError):
        _connect(tmp_path, library_path, metadata, password="wrong-password")
    error_output = capfd.readouterr().err
    assert '"event":"auth_failure"' in error_output
    assert f'"role":"{LOCAL_ROLE}"' in error_output
    assert '"method":"scram-sha-256"' in error_output
    assert '"remote":"embedded"' in error_output
    assert '"sqlstate":"28P01"' in error_output
    assert "wrong-password" not in error_output


def test_embedded_pg_catalog_exposes_roles_acl_and_privilege_helpers(tmp_path, library_path):
    metadata = tmp_path / "metadata.duckdb"
    lake = tmp_path / "lake"
    superuser = _connect(tmp_path, library_path, metadata)
    try:
        superuser.sql(f"CREATE DATABASE IF NOT EXISTS exp LOCATION '{lake}'")
        superuser.sql("USE exp")
        superuser.sql("CREATE SCHEMA s")
        superuser.sql("CREATE TABLE s.t (id BIGINT)")
        superuser.sql("INSERT INTO exp.s.t VALUES (1)")
        superuser.sql("CREATE ROLE analyst WITH LOGIN PASSWORD 'analyst-secret'")
        superuser.sql("CREATE ROLE readers")
        superuser.sql("GRANT readers TO analyst")
        superuser.sql("GRANT USAGE ON SCHEMA exp.s TO analyst")
        superuser.sql("GRANT CONNECT ON DATABASE exp TO analyst")
        superuser.sql("GRANT SELECT ON TABLE exp.s.t TO readers")
        rows = superuser.sql(
            "SELECT id, name FROM __hyleon_role_list() ORDER BY id"
        ).to_pylist()
        ids = {row["name"]: int(row["id"]) for row in rows}
        membership_ids = [
            int(row["id"])
            for row in superuser.sql(
                "SELECT id FROM __hyleon_role_member_list()"
            ).to_pylist()
        ]
    finally:
        superuser.close()

    analyst = _connect(
        tmp_path,
        library_path,
        metadata,
        role="analyst",
        password="analyst-secret",
        catalogs=[{"name": "exp", "location": str(lake), "read_only": False}],
    )
    try:
        analyst.sql("USE exp")
        roles = analyst.sql(
            "SELECT oid, rolname, rolsuper, rolcanlogin, rolpassword "
            "FROM pg_catalog.pg_roles ORDER BY oid"
        ).to_pylist()
        by_name = {row["rolname"]: row for row in roles}
        assert by_name["analyst"]["rolpassword"] == "********"
        assert by_name["analyst"]["rolcanlogin"] is True
        assert by_name["readers"]["rolcanlogin"] is False
        assert by_name["analyst"]["rolsuper"] is False
        assert by_name[LOCAL_ROLE]["rolsuper"] is True
        assert [row["usename"] for row in analyst.sql(
            "SELECT usename FROM pg_catalog.pg_user ORDER BY usename"
        ).to_pylist()] == ["analyst", LOCAL_ROLE]

        members = analyst.sql(
            "SELECT oid, roleid, member, grantor, admin_option, inherit_option, set_option "
            "FROM pg_catalog.pg_auth_members"
        ).to_pylist()
        assert members == [
            {
                "oid": membership_ids[0],
                "roleid": ids["readers"],
                "member": ids["analyst"],
                "grantor": ids[LOCAL_ROLE],
                "admin_option": False,
                "inherit_option": True,
                "set_option": False,
            }
        ]
        groups = analyst.sql(
            "SELECT groname, grosysid, grolist FROM pg_catalog.pg_group ORDER BY groname"
        ).to_pylist()
        assert groups == [
            {
                "groname": "readers",
                "grosysid": ids["readers"],
                "grolist": [ids["analyst"]],
            }
        ]
        assert analyst.sql(
            f"SELECT pg_get_userbyid({ids['analyst']}) AS name, "
            f"pg_get_userbyid(0) AS fallback"
        ).to_pylist() == [{"name": "analyst", "fallback": LOCAL_ROLE}]

        relation = analyst.sql(
            "SELECT c.relowner, n.nspowner, d.datdba, c.relacl::VARCHAR AS relacl "
            "FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "JOIN pg_catalog.pg_database d ON d.datname = 'exp' "
            "WHERE c.relname = 't'"
        ).to_pylist()
        assert relation[0]["relowner"] == ids[LOCAL_ROLE]
        assert relation[0]["nspowner"] == ids[LOCAL_ROLE]
        assert relation[0]["datdba"] == ids[LOCAL_ROLE]
        assert f"readers=r/{LOCAL_ROLE}" in relation[0]["relacl"]

        assert analyst.sql(
            "SELECT has_table_privilege('exp.s.t', 'SELECT') AS select_ok, "
            "has_table_privilege(current_user(), 'exp.s.t', 'INSERT') AS insert_ok, "
            "has_schema_privilege('exp.s', 'USAGE') AS schema_ok, "
            "has_database_privilege('exp', 'CONNECT') AS database_ok, "
            f"has_table_privilege('{LOCAL_ROLE}', 'exp.s.t', 'INSERT') AS super_ok"
        ).to_pylist() == [
            {
                "select_ok": True,
                "insert_ok": False,
                "schema_ok": True,
                "database_ok": True,
                "super_ok": True,
            }
        ]
        metrics = analyst.sql(
            "SELECT metric, value, details FROM pg_catalog.hyleon_security_metrics()"
        ).to_pylist()
        assert any(
            row["metric"] == "auth_successes" and row["value"] >= 1 for row in metrics
        )
        assert any(
            row["metric"] == "connections_by_role"
            and '"role":"analyst"' in row["details"]
            and row["value"] >= 1
            for row in metrics
        )
        assert any(row["metric"] == "roles" and row["value"] >= 3 for row in metrics)
        assert any(row["metric"] == "role_members" and row["value"] >= 1 for row in metrics)
        assert any(row["metric"] == "privileges" and row["value"] >= 3 for row in metrics)
        with pytest.raises(hyleon.PermissionException):
            analyst.sql("INSERT INTO exp.s.t VALUES (2)")
        metrics = analyst.sql(
            "SELECT metric, value FROM pg_catalog.hyleon_security_metrics() "
            "WHERE metric = 'authorization_denials'"
        ).to_pylist()
        assert metrics[0]["value"] >= 1
    finally:
        analyst.close()
