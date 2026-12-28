"""Tests for `check_tidy options`, the CheckOptions gate and its record writer."""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import check_tidy  # noqa: E402
import clang_tidy_config  # noqa: E402
import suppression_manifest  # noqa: E402

CONFIG = """Checks: >
  -*,
  misc-const-correctness
CheckOptions:
  misc-const-correctness.WarnPointersAsValues: true
"""

LEDGER = """src/a.cpp: misc-const-correctness

options:
  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1
"""

MODULES = ("check_tidy.py", "suppression_manifest.py", "gate_cli.py", "clang_tidy_config.py")


def repository(config: str = CONFIG, ledger: str = LEDGER) -> Path:
    root = Path(tempfile.mkdtemp())
    config_file = root / clang_tidy_config.CONFIG_NAME
    config_file.parent.mkdir(parents=True, exist_ok=True)
    config_file.write_text(config, encoding="utf-8")
    manifest_file = root / check_tidy.MANIFEST_NAME
    manifest_file.parent.mkdir(parents=True, exist_ok=True)
    manifest_file.write_text(ledger, encoding="utf-8")
    return root


def isolated(root: Path) -> Path:
    scripts = root / "scripts"
    scripts.mkdir(exist_ok=True)
    for module in MODULES:
        shutil.copyfile(Path(__file__).resolve().parents[1] / module, scripts / module)
    return scripts


def run_gate(scripts: Path, *arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(scripts / "check_tidy.py"), *arguments],
        cwd=str(scripts.parent),
        capture_output=True,
        text=True,
        check=False,
    )


class ReadManifestTest(unittest.TestCase):
    def test_the_options_block_is_read_out_of_the_document(self) -> None:
        root = repository()
        options, failures, document = check_tidy.read_manifest(root / check_tidy.MANIFEST_NAME)
        self.assertEqual(failures, [])
        self.assertEqual(
            [option.name for option in options], ["misc-const-correctness.WarnPointersAsValues"]
        )
        self.assertIsNotNone(document)

    def test_an_unreadable_ledger_has_no_verdict(self) -> None:
        root = repository()
        (root / check_tidy.MANIFEST_NAME).unlink()
        options, failures, document = check_tidy.read_manifest(root / check_tidy.MANIFEST_NAME)
        self.assertEqual(options, [])
        self.assertEqual(len(failures), 1)
        self.assertIsNone(document)

    def test_a_ledger_with_no_options_block_is_a_failure(self) -> None:
        root = repository(ledger="src/a.cpp: misc-const-correctness\n")
        options, failures, _ = check_tidy.read_manifest(root / check_tidy.MANIFEST_NAME)
        self.assertEqual(options, [])
        self.assertTrue(any("has no `options:` block" in failure for failure in failures))


class RecordTest(unittest.TestCase):
    def test_record_leaves_the_entries_alone(self) -> None:
        root = repository()
        ledger = root / check_tidy.MANIFEST_NAME
        before = ledger.read_text(encoding="utf-8")
        failures, refusals = check_tidy.record(root)
        self.assertEqual((failures, refusals), ([], []))
        after = ledger.read_text(encoding="utf-8")
        self.assertIn("src/a.cpp: misc-const-correctness", after)
        self.assertEqual(
            suppression_manifest.parse(before, suppression_manifest.NO_LINT_SUPPRESSION).counts(
                suppression_manifest.NO_LINT_SUPPRESSION
            ),
            suppression_manifest.parse(after, suppression_manifest.NO_LINT_SUPPRESSION).counts(
                suppression_manifest.NO_LINT_SUPPRESSION
            ),
        )

    def test_record_rewrites_the_values(self) -> None:
        root = repository()
        (root / clang_tidy_config.CONFIG_NAME).write_text(CONFIG, encoding="utf-8")
        check_tidy.record(root)
        self.assertIn(
            "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
            (root / check_tidy.MANIFEST_NAME).read_text(encoding="utf-8"),
        )

    def test_record_leaves_a_ledger_alone_when_an_option_is_unregistered(self) -> None:
        root = repository(ledger="src/a.cpp: misc-const-correctness\n")
        (root / clang_tidy_config.CONFIG_NAME).write_text(CONFIG, encoding="utf-8")
        ledger = root / check_tidy.MANIFEST_NAME
        before = ledger.read_bytes()
        failures, refusals = check_tidy.record(root)
        self.assertTrue(failures)
        self.assertEqual(refusals, [])
        self.assertEqual(ledger.read_bytes(), before)

    def test_record_keeps_the_previous_ledger_in_the_backup(self) -> None:
        root = repository()
        before = (root / check_tidy.MANIFEST_NAME).read_text(encoding="utf-8")
        check_tidy.record(root)
        self.assertEqual(
            suppression_manifest.backup_path(root / check_tidy.MANIFEST_NAME, root).read_text(
                encoding="utf-8"
            ),
            before,
        )

    def test_record_refuses_when_a_directive_is_unregistered(self) -> None:
        root = repository(ledger="")
        (root / clang_tidy_config.CONFIG_NAME).write_text(CONFIG, encoding="utf-8")
        ledger = root / check_tidy.MANIFEST_NAME
        before = ledger.read_bytes()
        failures, _ = check_tidy.record(root)
        self.assertTrue(failures)
        self.assertEqual(ledger.read_bytes(), before)


class GateTest(unittest.TestCase):
    def test_an_unreadable_clang_tidy_has_no_verdict(self) -> None:
        root = repository()
        (root / clang_tidy_config.CONFIG_NAME).unlink()
        finished = run_gate(isolated(root), "options")
        self.assertEqual(finished.returncode, 2)
        self.assertIn("no verdict", finished.stdout + finished.stderr)

    def test_an_unregistered_option_is_a_failure(self) -> None:
        root = repository(
            config=CONFIG + "  readability-function-size.BranchThreshold: 18\n",
        )
        finished = run_gate(isolated(root), "options")
        self.assertEqual(finished.returncode, 1)
        self.assertIn("BranchThreshold", finished.stdout + finished.stderr)

    def test_a_ledger_without_the_options_block_is_a_failure(self) -> None:
        root = repository(ledger="src/a.cpp: misc-const-correctness\n")
        finished = run_gate(isolated(root), "options")
        self.assertEqual(finished.returncode, 1)

    def test_the_gate_stops_claiming_enforcement_when_it_has_no_verdict(self) -> None:
        root = repository()
        (root / clang_tidy_config.CONFIG_NAME).unlink()
        finished = run_gate(isolated(root), "options")
        self.assertNotIn("enforced against", finished.stdout + finished.stderr)

    def test_an_unreadable_clang_tidy_names_the_config_file(self) -> None:
        root = repository()
        (root / clang_tidy_config.CONFIG_NAME).unlink()
        with self.assertRaises(ValueError) as caught:
            clang_tidy_config.clang_tidy_options_from(root / clang_tidy_config.CONFIG_NAME)
        self.assertIn("clang-tidy: cannot be read", str(caught.exception))

    def test_a_malformed_clang_tidy_names_the_config_file(self) -> None:
        root = repository(config="Checks: >\n  -*,\n  misc-const-correctness\n")
        with self.assertRaises(ValueError) as caught:
            clang_tidy_config.clang_tidy_options_from(root / clang_tidy_config.CONFIG_NAME)
        self.assertIn("clang-tidy: no CheckOptions entry", str(caught.exception))

    def test_checks_from_config_names_the_whole_path(self) -> None:
        root = repository(config="CheckOptions:\n  a: b\n")
        with self.assertRaises(ValueError) as caught:
            clang_tidy_config.checks_from_config(root / clang_tidy_config.CONFIG_NAME)
        self.assertIn(
            f"{root / clang_tidy_config.CONFIG_NAME}: no Checks entry", str(caught.exception)
        )


if __name__ == "__main__":
    unittest.main()
