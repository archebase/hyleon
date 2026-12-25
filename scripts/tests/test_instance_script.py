#!/usr/bin/env python3
"""Guards the start, status and stop cycle of scripts/instance.sh.

The start command reads the process id and the listening address that
server_start_and_await records. When the helper runs in a command substitution
those assignments stay in the subshell: the pid the caller holds is unset, the
server the caller has just started stays behind, and the status subcommand
reports nothing. Each case here runs the real script in a scratch checkout
whose hyleon-server is a stub that reports a listening address.
"""

from __future__ import annotations

import os
import shutil
import signal
import socket
import stat
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ("instance.sh", "lib.sh", "worktree_env.sh")
DEPLOYMENT = ROOT / "integration_test/regress/deployments/rw.toml"

STUB_SERVER = """#!/usr/bin/env bash
set -euo pipefail
config=''
while (($# > 0)); do
  case "$1" in
    --config)
      config="$2"
      shift 2
      ;;
    *)
      shift
      ;;
  esac
done
port="$(sed -n 's/^port = \\([0-9][0-9]*\\)$/\\1/p' "$config" | head -n 1)"
if [[ -z "$port" || "$port" == 0 ]]; then
  port=45999
fi
echo "hyleon-server: listening on 127.0.0.1:$port metadata=duckdb default_catalog=hyleon"
trap 'exit 0' TERM INT
while true; do
  sleep 1
done
"""


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def process_alive(pid: str) -> bool:
    try:
        os.kill(int(pid), 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:
        state = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8").rsplit(")", 1)[1].split()[0]
    except (OSError, IndexError):
        return False
    return state != "Z"


def scratch_processes(root: Path) -> list[int]:
    found = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            command = (entry / "cmdline").read_bytes()
        except OSError:
            continue
        if str(root).encode() in command:
            found.append(int(entry.name))
    return found


class Checkout:
    """A throwaway repository root with scripts/ and the deployment template."""

    def __init__(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="hyleon-instance-script-"))
        self.state = self.root / ".agent-tmp"
        self.port = free_port()
        self.binary = self.root / "bin/hyleon-server"
        self.template = self.root / "integration_test/regress/deployments/rw.toml"

    def __enter__(self) -> Checkout:
        (self.root / "scripts").mkdir()
        for name in SCRIPTS:
            shutil.copy2(ROOT / "scripts" / name, self.root / "scripts" / name)
        self.binary.parent.mkdir()
        self.binary.write_text(STUB_SERVER, encoding="utf-8")
        self.binary.chmod(self.binary.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        self.template.parent.mkdir(parents=True)
        rendered = DEPLOYMENT.read_text(encoding="utf-8").replace("port = 0", f"port = {self.port}")
        self.template.write_text(rendered, encoding="utf-8")
        return self

    def __exit__(self, *_: object) -> None:
        for pid in scratch_processes(self.root):
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        shutil.rmtree(self.root, ignore_errors=True)

    def run(self, *arguments: str) -> subprocess.CompletedProcess[str]:
        environment = dict(os.environ)
        environment["TMPDIR"] = str(self.state)
        environment.pop("HYLEON_SERVER_ADDR", None)
        environment.pop("HYLEON_SERVER_PORT", None)
        return subprocess.run(
            ["bash", str(self.root / "scripts/instance.sh"), *arguments],
            cwd=self.root,
            env=environment,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )

    def recorded(self, key: str) -> str:
        agent_env = self.root / ".agent.env"
        if not agent_env.exists():
            return ""
        lines = agent_env.read_text(encoding="utf-8").splitlines()
        return "\n".join(line.split("=", 1)[1] for line in lines if line.startswith(f"{key}="))

    def pid_file(self) -> Path:
        return self.state / "hyleon-instance.pid"

    def read_pid(self) -> str:
        return self.pid_file().read_text(encoding="utf-8").strip()


class InstanceStartTest(unittest.TestCase):
    def test_start_reports_the_address_and_stop_ends_the_server(self) -> None:
        with Checkout() as checkout:
            started = checkout.run("start", "--binary", str(checkout.binary))
            self.assertEqual(started.returncode, 0, started.stderr)
            self.assertIn("started", started.stdout)
            pid = checkout.read_pid()
            self.assertTrue(pid.isdigit())
            self.assertTrue(process_alive(pid))
            address = checkout.recorded("HYLEON_SERVER_ADDR")
            self.assertTrue(address.startswith("127.0.0.1:"), address)
            self.assertEqual(checkout.recorded("HYLEON_SERVER_PORT"), address.rsplit(":", 1)[1])

            status = checkout.run("status")
            self.assertEqual(status.returncode, 0, status.stderr)
            self.assertIn(f"(pid {pid})", status.stdout)
            self.assertIn(address, status.stdout)

            stopped = checkout.run("stop")
            self.assertEqual(stopped.returncode, 0, stopped.stderr)
            self.assertIn(f"pid {pid}", stopped.stdout)
            self.assertFalse(process_alive(pid), f"hyleon-server {pid} outlived stop")
            self.assertFalse(checkout.pid_file().exists())

    def test_start_leaves_no_server_when_the_server_exits_during_startup(self) -> None:
        with Checkout() as checkout:
            checkout.binary.write_text("#!/usr/bin/env bash\nexit 1\n", encoding="utf-8")
            started = checkout.run("start", "--binary", str(checkout.binary))
            self.assertNotEqual(started.returncode, 0)
            self.assertFalse(checkout.pid_file().exists())
            self.assertEqual(scratch_processes(checkout.root), [])

    @unittest.skipUnless(Path("/proc/self/stat").exists(), "requires Linux /proc")
    def test_liveness_does_not_require_ps(self) -> None:
        command = (
            "source scripts/lib.sh; /bin/sleep 5 & pid=$!; "
            'PATH=/nonexistent server_process_alive "$pid"; rc=$?; kill "$pid" 2>/dev/null || true; exit "$rc"'
        )
        result = subprocess.run(
            ["bash", "-c", command],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_second_start_reuses_the_running_server(self) -> None:
        with Checkout() as checkout:
            first = checkout.run("start", "--binary", str(checkout.binary))
            self.assertEqual(first.returncode, 0, first.stderr)
            pid = checkout.read_pid()
            second = checkout.run("start", "--binary", str(checkout.binary))
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already running", second.stdout)
            self.assertEqual(checkout.read_pid(), pid)
            checkout.run("stop")
            deadline = time.monotonic() + 10
            while process_alive(pid) and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertFalse(process_alive(pid))


if __name__ == "__main__":
    unittest.main()
