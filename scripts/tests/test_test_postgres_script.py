import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest


class TestPostgresScriptTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        os.chmod(self.tmp.name, 0o755)
        self.state = pathlib.Path(self.tmp.name) / "state"
        self.script = pathlib.Path(__file__).resolve().parents[1] / "test_postgres.sh"
        self.env = os.environ.copy()
        self.env["HYLEON_TEST_POSTGRES_STATE_DIR"] = str(self.state)
        if (
            not shutil.which("initdb")
            and not pathlib.Path("/usr/lib/postgresql/16/bin/initdb").exists()
        ):
            self.skipTest("PostgreSQL 16 server binaries are not installed")
        if os.geteuid() == 0 and not shutil.which("runuser") and not shutil.which("su"):
            self.skipTest("no way to run PostgreSQL as a non-root user")

    def tearDown(self):
        self.tmp.cleanup()

    def test_start_status_stop(self):
        started = subprocess.run(
            [str(self.script), "start"],
            env=self.env,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(started.returncode, 0, started.stderr)
        try:
            status = subprocess.run(
                [str(self.script), "status"],
                env=self.env,
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(status.returncode, 0, status.stderr)
            self.assertIn("running on 127.0.0.1:", status.stdout)
            dsn = subprocess.run(
                [str(self.script), "dsn"],
                env=self.env,
                text=True,
                capture_output=True,
                check=True,
            ).stdout.strip()
            self.assertIn("dbname=hyleon_metadata_test", dsn)
            self.assertIn("user=hyleon", dsn)
            self.assertIn("export HYLEON_METADATA_TEST_DSN=", started.stdout)
        finally:
            stopped = subprocess.run(
                [str(self.script), "stop"],
                env=self.env,
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(stopped.returncode, 0, stopped.stderr)
        self.assertFalse(self.state.exists())


if __name__ == "__main__":
    unittest.main()
