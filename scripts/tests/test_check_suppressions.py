"""Tests for `check_suppressions`, the cppcheck and NOLINT ledger gates and their writer."""

from __future__ import annotations

import contextlib
import io
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import check_suppressions as gate  # noqa: E402
import clang_tidy_config  # noqa: E402
import suppression_manifest  # noqa: E402

CHECKS = "Checks: >\n  -*,\n  bugprone-*,\n  misc-const-correctness\n"

NOLINT_LEDGER = "\n".join(
    [
        "src/clean.cpp: misc-const-correctness",
        "src/kept.cpp: misc-const-correctness",
        "",
        "options:",
        "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
        "",
    ]
)

CPPCHECK_LEDGER = "\n".join(
    [
        "src/clean.cpp: containerOutOfBounds",
        "src/kept.cpp: containerOutOfBounds",
        "",
    ]
)

BLANK = ""
OPTIONS_HEADER = "options:"
OPTIONS_LINE = "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1"


def repository(
    ledger: str, sources: dict[str, str] | None = None, name: str = gate.NOLINT_MANIFEST_NAME
) -> Path:
    root = Path(tempfile.mkdtemp())
    (root / "src").mkdir()
    config = root / clang_tidy_config.CONFIG_NAME
    config.parent.mkdir(parents=True, exist_ok=True)
    config.write_text(CHECKS, encoding="utf-8")
    manifest = root / name
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(ledger, encoding="utf-8")
    for relative, text in (
        sources if sources is not None else {"src/a.cpp": "int a = 0;\n"}
    ).items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return root


def quietly(callable_object, *arguments):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        status = callable_object(*arguments)
    return status, out.getvalue() + err.getvalue()


class NolintScanTest(unittest.TestCase):
    def test_a_directive_with_no_entry_is_a_failure(self) -> None:
        root = repository("", {"src/a.cpp": "// NOLINT(misc-const-correctness)\nint a = 0;\n"})
        scan = gate.scan_nolint(root=root)
        self.assertTrue(scan.failures)
        self.assertEqual(scan.inconclusive, [])

    def test_an_entry_with_no_directive_is_a_failure(self) -> None:
        root = repository("src/a.cpp: misc-const-correctness\n", {"src/a.cpp": "int a = 0;\n"})
        scan = gate.scan_nolint(root=root)
        self.assertTrue(any("back no directive" in failure for failure in scan.failures))

    def test_a_missing_ledger_has_no_verdict(self) -> None:
        root = repository("", {"src/a.cpp": "int a = 0;\n"})
        (root / gate.NOLINT_MANIFEST_NAME).unlink()
        scan = gate.scan_nolint(root=root)
        self.assertEqual(len(scan.inconclusive), 1)

    def test_a_missing_source_directory_has_no_verdict(self) -> None:
        root = repository(NOLINT_LEDGER)
        shutil.rmtree(root / "src")
        scan = gate.scan_nolint(root=root)
        self.assertEqual(len(scan.inconclusive), 1)

    def test_an_unparsable_checks_list_has_no_verdict(self) -> None:
        root = repository(NOLINT_LEDGER)
        (root / clang_tidy_config.CONFIG_NAME).write_text("Checks: ''\n", encoding="utf-8")
        scan = gate.scan_nolint(root=root)
        self.assertEqual(len(scan.inconclusive), 1)

    def test_a_directory_with_no_source_has_no_verdict(self) -> None:
        root = repository(NOLINT_LEDGER, {})
        scan = gate.scan_nolint(root=root)
        self.assertEqual(scan.files, 0)
        self.assertEqual(len(scan.inconclusive), 1)


class WriterTest(unittest.TestCase):
    def test_the_writer_keeps_the_options_block(self) -> None:
        root = repository(
            NOLINT_LEDGER, {"src/a.cpp": "// NOLINT(misc-const-correctness)\nint a = 0;\n"}
        )
        path = root / gate.NOLINT_MANIFEST_NAME
        self.assertEqual(gate.write_nolint_manifest(False, root), [])
        self.assertEqual(
            path.read_text(encoding="utf-8"),
            "src/a.cpp: misc-const-correctness\n\n" + OPTIONS_HEADER + "\n" + OPTIONS_LINE + "\n",
        )

    def test_the_writer_is_idempotent(self) -> None:
        root = repository(
            NOLINT_LEDGER, {"src/a.cpp": "// NOLINT(misc-const-correctness)\nint a = 0;\n"}
        )
        path = root / gate.NOLINT_MANIFEST_NAME
        gate.write_nolint_manifest(False, root)
        first = path.read_text(encoding="utf-8")
        gate.write_nolint_manifest(False, root)
        self.assertEqual(path.read_text(encoding="utf-8"), first)

    def test_an_empty_scan_leaves_the_ledger_alone_unless_asked(self) -> None:
        root = repository(NOLINT_LEDGER)
        path = root / gate.NOLINT_MANIFEST_NAME
        before = path.read_bytes()
        refusals = gate.write_nolint_manifest(False, root)
        self.assertTrue(any("--allow-empty" in refusal for refusal in refusals))
        self.assertEqual(path.read_bytes(), before)

    def test_an_empty_scan_writes_an_empty_ledger_when_asked(self) -> None:
        root = repository(NOLINT_LEDGER)
        path = root / gate.NOLINT_MANIFEST_NAME
        self.assertEqual(gate.write_nolint_manifest(True, root), [])
        after = path.read_text(encoding="utf-8")
        self.assertNotIn("src/clean.cpp", after)
        self.assertIn(OPTIONS_LINE, after)
        self.assertIn(OPTIONS_HEADER, after)

    def test_an_unreadable_source_leaves_the_ledger_alone(self) -> None:
        root = repository(NOLINT_LEDGER)
        shutil.rmtree(root / "src")
        path = root / gate.NOLINT_MANIFEST_NAME
        before = path.read_bytes()
        refusals = gate.write_nolint_manifest(False, root)
        self.assertTrue(refusals)
        self.assertEqual(path.read_bytes(), before)

    def test_no_source_at_all_leaves_the_ledger_alone(self) -> None:
        root = repository(NOLINT_LEDGER, {})
        path = root / gate.NOLINT_MANIFEST_NAME
        before = path.read_bytes()
        self.assertTrue(gate.write_nolint_manifest(True, root))
        self.assertEqual(path.read_bytes(), before)

    def test_an_unparsable_checks_list_leaves_the_ledger_alone(self) -> None:
        root = repository(NOLINT_LEDGER)
        (root / clang_tidy_config.CONFIG_NAME).write_text("Checks: ''\n", encoding="utf-8")
        path = root / gate.NOLINT_MANIFEST_NAME
        before = path.read_bytes()
        self.assertTrue(gate.write_nolint_manifest(False, root))
        self.assertEqual(path.read_bytes(), before)

    def test_a_ledger_holding_a_line_the_format_does_not_know_is_not_rewritten(self) -> None:
        root = repository(f"{NOLINT_LEDGER}this line is free text\n")
        path = root / gate.NOLINT_MANIFEST_NAME
        before = path.read_bytes()
        self.assertTrue(gate.write_nolint_manifest(False, root))
        self.assertEqual(path.read_bytes(), before)

    def test_the_writer_accepts_a_ledger_with_no_options_block(self) -> None:
        root = repository(
            "src/a.cpp: misc-const-correctness\n",
            {"src/a.cpp": "// NOLINT(misc-const-correctness)\n"},
        )
        path = root / gate.NOLINT_MANIFEST_NAME
        self.assertEqual(gate.write_nolint_manifest(False, root), [])
        self.assertEqual(path.read_text(encoding="utf-8"), "src/a.cpp: misc-const-correctness\n")

    def test_the_cppcheck_writer_keeps_its_own_shape(self) -> None:
        root = repository(
            CPPCHECK_LEDGER,
            {"src/a.cpp": "// cppcheck-suppress containerOutOfBounds\nint a = 0;\n"},
            name=gate.CPPCHECK_MANIFEST_NAME,
        )
        path = root / gate.CPPCHECK_MANIFEST_NAME
        self.assertEqual(gate.write_cppcheck_manifest(False, root), [])
        self.assertEqual(path.read_text(encoding="utf-8"), "src/a.cpp: containerOutOfBounds\n")

    def test_the_cppcheck_writer_refuses_an_empty_scan(self) -> None:
        root = repository(CPPCHECK_LEDGER, name=gate.CPPCHECK_MANIFEST_NAME)
        path = root / gate.CPPCHECK_MANIFEST_NAME
        before = path.read_bytes()
        self.assertTrue(gate.write_cppcheck_manifest(False, root))
        self.assertEqual(path.read_bytes(), before)

    def test_a_written_ledger_parses_back_to_the_registry(self) -> None:
        root = repository(NOLINT_LEDGER, {"src/a.cpp": "// NOLINT(A, B)\n"})
        registry = Counter({("src/a.cpp", "A"): 1, ("src/a.cpp", "B"): 1})
        self.assertEqual(
            gate.write_manifest(
                root / gate.NOLINT_MANIFEST_NAME,
                gate.NOLINT_MANIFEST_CONTRACT,
                registry,
                False,
                root,
            ),
            [],
        )
        document = suppression_manifest.read(
            root / gate.NOLINT_MANIFEST_NAME, suppression_manifest.NO_LINT_SUPPRESSION
        )
        self.assertEqual(
            sorted(
                (entry.path, entry.id)
                for entry in document.entries(suppression_manifest.NO_LINT_SUPPRESSION)
            ),
            [("src/a.cpp", "A"), ("src/a.cpp", "B")],
        )

    def test_the_previous_ledger_is_copied_before_the_rewrite(self) -> None:
        root = repository(NOLINT_LEDGER, {"src/a.cpp": "// NOLINT(misc-const-correctness)\n"})
        before = (root / gate.NOLINT_MANIFEST_NAME).read_text(encoding="utf-8")
        gate.write_nolint_manifest(False, root)
        kept = suppression_manifest.backup_path(root / gate.NOLINT_MANIFEST_NAME, root)
        self.assertEqual(kept.read_text(encoding="utf-8"), before)


MODULES = (
    "check_suppressions.py",
    "suppression_manifest.py",
    "gate_cli.py",
    "clang_tidy_config.py",
)


def isolated(
    ledger: str, sources: dict[str, str], name: str = gate.NOLINT_MANIFEST_NAME
) -> tuple[Path, Path]:
    root = repository(ledger, sources, name=name)
    scripts = root / "scripts"
    scripts.mkdir(exist_ok=True)
    for module in MODULES:
        shutil.copyfile(Path(__file__).resolve().parents[1] / module, scripts / module)
    return root, scripts


def run_gate(scripts: Path, *arguments: str) -> subprocess.CompletedProcess:
    finished = subprocess.run(
        [sys.executable, str(scripts / "check_suppressions.py"), *arguments],
        cwd=str(scripts.parent),
        capture_output=True,
        text=True,
        check=False,
    )
    return finished


def command_line(
    ledger: str, sources: dict[str, str], *arguments: str, name: str = gate.NOLINT_MANIFEST_NAME
):
    root, scripts = isolated(ledger, sources, name=name)
    return run_gate(scripts, *arguments), (root / name).read_bytes()


class CommandLineTest(unittest.TestCase):
    def test_the_write_flag_writes_the_scan(self) -> None:
        finished, written = command_line(
            NOLINT_LEDGER,
            {"src/a.cpp": "// NOLINT(misc-const-correctness)\n"},
            "nolint",
            "--write-manifest",
        )
        self.assertEqual(finished.returncode, 0, finished.stdout + finished.stderr)
        self.assertEqual(
            written.decode(),
            "src/a.cpp: misc-const-correctness\n\n" + OPTIONS_HEADER + "\n" + OPTIONS_LINE + "\n",
        )

    def test_the_write_flag_refuses_an_empty_scan_and_leaves_the_ledger(self) -> None:
        finished, written = command_line(
            NOLINT_LEDGER, {"src/a.cpp": "int a = 0;\n"}, "nolint", "--write-manifest"
        )
        self.assertEqual(finished.returncode, 2)
        self.assertIn("--allow-empty", finished.stdout + finished.stderr)
        self.assertEqual(written, NOLINT_LEDGER.encode())

    def test_allow_empty_lets_an_empty_scan_keep_the_options_block(self) -> None:
        finished, written = command_line(
            NOLINT_LEDGER,
            {"src/a.cpp": "int a = 0;\n"},
            "nolint",
            "--write-manifest",
            "--allow-empty",
        )
        self.assertEqual(finished.returncode, 0, finished.stdout + finished.stderr)
        self.assertEqual(written.decode(), "\n" + OPTIONS_HEADER + "\n" + OPTIONS_LINE + "\n")

    def test_allow_empty_is_not_accepted_without_a_source(self) -> None:
        finished, written = command_line(
            NOLINT_LEDGER, {}, "nolint", "--write-manifest", "--allow-empty"
        )
        self.assertEqual(finished.returncode, 2)
        self.assertIn("no C++ source", finished.stdout + finished.stderr)
        self.assertEqual(written, NOLINT_LEDGER.encode())

    def test_an_unreadable_source_directory_leaves_the_ledger(self) -> None:
        finished, written = command_line(NOLINT_LEDGER, {}, "nolint", "--write-manifest")
        self.assertEqual(finished.returncode, 2)
        self.assertEqual(written, NOLINT_LEDGER.encode())

    def test_an_unparsable_checks_list_leaves_the_ledger(self) -> None:
        root, scripts = isolated(NOLINT_LEDGER, {"src/a.cpp": "int a = 0;\n"})
        (root / clang_tidy_config.CONFIG_NAME).write_text("Checks: ''\n", encoding="utf-8")
        finished = run_gate(scripts, "nolint", "--write-manifest")
        self.assertEqual(finished.returncode, 2)
        self.assertEqual((root / gate.NOLINT_MANIFEST_NAME).read_bytes(), NOLINT_LEDGER.encode())

    def test_the_read_only_gate_reports_a_missing_ledger_as_two(self) -> None:
        root, scripts = isolated(NOLINT_LEDGER, {"src/a.cpp": "int a = 0;\n"})
        (root / gate.NOLINT_MANIFEST_NAME).unlink()
        finished = run_gate(scripts, "nolint")
        self.assertEqual(finished.returncode, 2)
        self.assertIn("no verdict", finished.stdout + finished.stderr)

    def test_the_read_only_gate_reports_a_source_directory_absent_as_two(self) -> None:
        root, scripts = isolated(NOLINT_LEDGER, {"src/a.cpp": "int a = 0;\n"})
        shutil.rmtree(root / "src")
        finished = run_gate(scripts, "nolint")
        self.assertEqual(finished.returncode, 2)


if __name__ == "__main__":
    unittest.main()
