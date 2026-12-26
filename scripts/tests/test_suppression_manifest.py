"""Tests for `suppression_manifest`, the one owner of the lint suppression ledger format."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import suppression_manifest as manifest  # noqa: E402

NOLINT_TEXT = "\n".join(
    [
        "src/metadata/metadata_duckdb.cpp: concurrency-mt-unsafe",
        "src/pgwire/copy.cpp: readability-function-cognitive-complexity",
        "",
        "options:",
        "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
        "  readability-function-size.LineThreshold 40..100 at-most 100",
        "",
    ]
)

NO_ENTRY_TEXT = "\n".join(
    [
        "options:",
        "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
        "",
    ]
)

CPPCHECK_TEXT = "\n".join(
    [
        "src/pgwire/test/catalog_compat_test.cpp: containerOutOfBounds",
        "src/physical_ai/include/exception_classify.hpp: rethrowNoCurrentException",
        "",
    ]
)

BASELINE_TEXT = "\n".join(
    [
        "constStatement:src/physical_ai/quality/series_aggregates.cpp",
        "duplInheritedMember:src/physical_ai/lance/lance_delete.cpp",
        "",
    ]
)


def entries(document: manifest.Document, forms: manifest.Forms) -> list[tuple[str, str]]:
    return [(entry.path, entry.id) for entry in document.entries(forms)]


class RoundTripTest(unittest.TestCase):
    def test_every_ledger_shape_renders_its_input(self) -> None:
        for text, forms in (
            (NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION),
            (NO_ENTRY_TEXT, manifest.NO_LINT_SUPPRESSION),
            (CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION),
            (BASELINE_TEXT, manifest.CPPCHECK_BASELINE),
        ):
            with self.subTest(forms=forms.name):
                self.assertEqual(manifest.render(manifest.parse(text, forms)), text)

    def test_repository_ledgers_render_their_input(self) -> None:
        for name, forms in (
            (manifest.NOLINT_MANIFEST_NAME, manifest.NO_LINT_SUPPRESSION),
            (manifest.CPPCHECK_SUPPRESSION_MANIFEST_NAME, manifest.CPPCHECK_SUPPRESSION),
            (manifest.CPPCHECK_BASELINE_MANIFEST_NAME, manifest.CPPCHECK_BASELINE),
        ):
            path = manifest.DEFAULT_ROOT / name
            with self.subTest(name=name):
                text = path.read_text(encoding="utf-8")
                self.assertEqual(
                    manifest.render(manifest.parse(text, forms)), text.rstrip("\n") + "\n"
                )

    def test_the_document_survives_a_second_product(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(
            manifest.parse(manifest.render(document), manifest.NO_LINT_SUPPRESSION), document
        )

    def test_a_missing_trailing_newline_is_restored_not_dropped(self) -> None:
        text = NOLINT_TEXT.rstrip("\n")
        self.assertEqual(
            manifest.render(manifest.parse(text, manifest.NO_LINT_SUPPRESSION)), f"{text}\n"
        )

    def test_empty_text_is_an_empty_document(self) -> None:
        self.assertEqual(manifest.render(manifest.parse("", manifest.NO_LINT_SUPPRESSION)), "")

    def test_entry_order_does_not_change_the_entries(self) -> None:
        first = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        second = manifest.parse(
            "\n".join(reversed(CPPCHECK_TEXT.splitlines())) + "\n", manifest.CPPCHECK_SUPPRESSION
        )
        self.assertEqual(
            sorted(entries(first, manifest.CPPCHECK_SUPPRESSION)),
            sorted(entries(second, manifest.CPPCHECK_SUPPRESSION)),
        )


class LineFormatTest(unittest.TestCase):
    def test_a_suppression_line_is_a_path_and_an_id(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(
            entries(document, manifest.NO_LINT_SUPPRESSION),
            [
                ("src/metadata/metadata_duckdb.cpp", "concurrency-mt-unsafe"),
                ("src/pgwire/copy.cpp", "readability-function-cognitive-complexity"),
            ],
        )

    def test_a_titled_section_body_is_never_an_entry(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual([section.header for section in document.sections], ["", "options:"])

    def test_a_baseline_line_puts_the_id_first(self) -> None:
        document = manifest.parse(BASELINE_TEXT, manifest.CPPCHECK_BASELINE)
        self.assertEqual(
            entries(document, manifest.CPPCHECK_BASELINE),
            [
                ("src/physical_ai/quality/series_aggregates.cpp", "constStatement"),
                ("src/physical_ai/lance/lance_delete.cpp", "duplInheritedMember"),
            ],
        )

    def test_an_entry_below_a_titled_section_is_still_an_entry(self) -> None:
        text = NOLINT_TEXT + "src/pgwire/copy.cpp: misc-const-correctness\n"
        document = manifest.parse(text, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual([section.header for section in document.sections], ["", "options:", ""])
        self.assertEqual(len(document.entries(manifest.NO_LINT_SUPPRESSION)), 3)
        self.assertEqual(len(document.titled("options:").lines), 2)
        self.assertEqual(manifest.render(document), text)

    def test_a_titled_section_keeps_the_free_text_below_its_header(self) -> None:
        text = "options:\n  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1\nthis line is free text\n"
        document = manifest.parse(text, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(document.entries(manifest.NO_LINT_SUPPRESSION), [])
        self.assertEqual(
            document.titled("options:").lines,
            [
                "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
                "this line is free text",
            ],
        )

    def test_a_duplicate_entry_is_counted_twice(self) -> None:
        text = "src/a.cpp: misc-const-correctness\nsrc/a.cpp: misc-const-correctness\n"
        document = manifest.parse(text, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(len(document.entries(manifest.NO_LINT_SUPPRESSION)), 2)

    def test_a_line_outside_the_shape_is_reported(self) -> None:
        text = "src/a.cpp: misc-const-correctness\nthis line is free text\n"
        status, failures = manifest.validate(_written(text), manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(status, manifest.OUTSIDE)
        self.assertEqual(len(failures), 1)
        self.assertIn("this line is free text", failures[0])

    def test_a_path_outside_src_is_outside_the_shape(self) -> None:
        with self.assertRaises(manifest.FormatError):
            manifest.parse_line("docs/a.md: misc-const-correctness", manifest.NO_LINT_SUPPRESSION)

    def test_an_id_that_is_not_a_literal_is_outside_the_shape(self) -> None:
        with self.assertRaises(manifest.FormatError):
            manifest.parse_line("src/a.cpp: bugprone-*", manifest.NO_LINT_SUPPRESSION)

    def test_an_unreadable_ledger_has_no_verdict(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            status, failures = manifest.validate(
                Path(directory) / "absent.txt", manifest.NO_LINT_SUPPRESSION
            )
        self.assertEqual(status, manifest.UNREADABLE)
        self.assertEqual(len(failures), 1)

    def test_the_repository_ledgers_validate(self) -> None:
        for name, forms in (
            (manifest.NOLINT_MANIFEST_NAME, manifest.NO_LINT_SUPPRESSION),
            (manifest.CPPCHECK_SUPPRESSION_MANIFEST_NAME, manifest.CPPCHECK_SUPPRESSION),
            (manifest.CPPCHECK_BASELINE_MANIFEST_NAME, manifest.CPPCHECK_BASELINE),
        ):
            with self.subTest(name=name):
                status, failures = manifest.validate(manifest.DEFAULT_ROOT / name, forms)
                self.assertEqual((status, failures), (0, []))

    def test_the_validate_command_reports_the_file(self) -> None:
        path = _written(NOLINT_TEXT)
        self.assertEqual(manifest.main(["validate", str(path), "--form", "nolint"]), 0)


def _written(text: str) -> Path:
    directory = Path(tempfile.mkdtemp())
    path = directory / "ledger.txt"
    path.write_text(text, encoding="utf-8")
    return path


class ReplaceEntriesTest(unittest.TestCase):
    def test_the_options_section_survives_a_replacement_byte_for_byte(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        before = document.titled("options:")
        document.replace_entries(
            manifest.NO_LINT_SUPPRESSION, document.counts(manifest.NO_LINT_SUPPRESSION)
        )
        self.assertIs(document.titled("options:"), before)
        self.assertEqual(
            document.titled("options:").lines,
            [
                "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1",
                "  readability-function-size.LineThreshold 40..100 at-most 100",
            ],
        )

    def test_a_replacement_keeps_the_entry_count_it_is_given(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        registry = document.counts(manifest.NO_LINT_SUPPRESSION)
        document.replace_entries(manifest.NO_LINT_SUPPRESSION, registry)
        self.assertEqual(document.counts(manifest.NO_LINT_SUPPRESSION), registry)

    def test_a_first_entry_is_written_into_the_untitled_section(self) -> None:
        document = manifest.parse(NO_ENTRY_TEXT, manifest.NO_LINT_SUPPRESSION)
        document.replace_entries(
            manifest.NO_LINT_SUPPRESSION, {manifest.Entry("src/a.cpp", "misc-const-correctness"): 1}
        )
        self.assertEqual(
            manifest.render(document),
            "src/a.cpp: misc-const-correctness\noptions:\n"
            "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1\n",
        )

    def test_a_removed_entry_leaves_the_rest_of_the_section_alone(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        document.replace_entries(
            manifest.NO_LINT_SUPPRESSION,
            {manifest.Entry("src/metadata/metadata_duckdb.cpp", "concurrency-mt-unsafe"): 1},
        )
        self.assertNotIn("src/pgwire/copy.cpp", manifest.render(document))
        self.assertIn("concurrency-mt-unsafe", manifest.render(document))


class ProblemsTest(unittest.TestCase):
    def test_nothing_is_refused_when_only_order_changed(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        after = manifest.parse(
            "\n".join(reversed(CPPCHECK_TEXT.splitlines())) + "\n", manifest.CPPCHECK_SUPPRESSION
        )
        self.assertEqual(manifest.problems(before, after, manifest.CPPCHECK_SUPPRESSION, False), [])

    def test_a_dropped_entry_is_refused(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        after = manifest.parse("", manifest.CPPCHECK_SUPPRESSION)
        refusals = manifest.problems(before, after, manifest.CPPCHECK_SUPPRESSION, True)
        self.assertTrue(any("drops entries" in refusal for refusal in refusals))

    def test_an_empty_ledger_is_refused_unless_asked_for(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        after = manifest.parse("", manifest.CPPCHECK_SUPPRESSION)
        refusals = manifest.problems(before, after, manifest.CPPCHECK_SUPPRESSION, False)
        self.assertTrue(any("--allow-empty" in refusal for refusal in refusals))

    def test_an_empty_ledger_with_allow_empty_is_not_refused_by_the_gate(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        after = manifest.parse("", manifest.CPPCHECK_SUPPRESSION)
        refusals = manifest.problems(before, after, manifest.CPPCHECK_SUPPRESSION, True)
        self.assertFalse(any("--allow-empty" in refusal for refusal in refusals))

    def test_a_line_no_entry_recognizes_is_refused(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.NO_LINT_SUPPRESSION)
        after = manifest.parse("free text\n", manifest.NO_LINT_SUPPRESSION)
        refusals = manifest.problems(before, after, manifest.NO_LINT_SUPPRESSION, True)
        self.assertTrue(any("free text" in refusal for refusal in refusals))

    def test_a_hand_built_document_that_does_not_parse_back_is_refused(self) -> None:
        document = manifest.Document(
            [manifest.Section("options:", ["src/a.cpp: misc-const-correctness"])]
        )
        refusals = manifest.problems(None, document, manifest.NO_LINT_SUPPRESSION, True)
        self.assertTrue(any("does not parse back" in refusal for refusal in refusals))

    def test_compare_raises_one_message(self) -> None:
        before = manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION)
        after = manifest.parse("", manifest.CPPCHECK_SUPPRESSION)
        with self.assertRaises(manifest.Refused):
            manifest.compare(before, after, manifest.CPPCHECK_SUPPRESSION, False)


class WriteAtomicTest(unittest.TestCase):
    def test_an_atomic_write_leaves_the_previous_version_behind(self) -> None:
        root = Path(tempfile.mkdtemp())
        path = root / Path(manifest.NOLINT_MANIFEST_NAME).name
        path.write_text(NOLINT_TEXT, encoding="utf-8")
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        document.replace_entries(
            manifest.NO_LINT_SUPPRESSION, {manifest.Entry("src/a.cpp", "misc-const-correctness"): 1}
        )
        manifest.write_atomic(path, document, root)
        self.assertEqual(
            path.read_text(encoding="utf-8"),
            "src/a.cpp: misc-const-correctness\n\noptions:\n"
            "  misc-const-correctness.WarnPointersAsValues 0..1 exactly 1\n"
            "  readability-function-size.LineThreshold 40..100 at-most 100\n",
        )
        self.assertEqual(manifest.backup_path(path, root).read_text(encoding="utf-8"), NOLINT_TEXT)

    def test_a_write_leaves_no_temporary_file(self) -> None:
        root = Path(tempfile.mkdtemp())
        path = root / Path(manifest.CPPCHECK_SUPPRESSION_MANIFEST_NAME).name
        path.write_text(CPPCHECK_TEXT, encoding="utf-8")
        manifest.write_atomic(
            path, manifest.parse(CPPCHECK_TEXT, manifest.CPPCHECK_SUPPRESSION), root
        )
        self.assertEqual(
            [item.name for item in root.iterdir() if item.name.startswith(".")],
            [],
        )
        self.assertTrue(path.is_file())


class WiringTest(unittest.TestCase):
    def test_the_scripts_tests_are_a_dependency_of_hyleon_check(self) -> None:
        tools = (manifest.DEFAULT_ROOT / "cmake" / "dev_tools.cmake").read_text(encoding="utf-8")
        self.assertIn("hyleon_check_scripts", tools)
        self.assertIn("unittest discover -s scripts/tests", tools)
        self.assertIn("hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_scripts)", tools)
        targets = (manifest.DEFAULT_ROOT / "cmake" / "hyleon_targets.cmake").read_text(
            encoding="utf-8"
        )
        self.assertIn("add_custom_target(hyleon_check DEPENDS ${hyleon_check_targets})", targets)
        self.assertEqual(
            len(list((manifest.DEFAULT_ROOT / "scripts" / "tests").glob("test_*.py"))), 5
        )

    def test_verify_runs_the_scripts_tests_in_the_ci_gate(self) -> None:
        verify = (manifest.DEFAULT_ROOT / "scripts" / "verify.sh").read_text(encoding="utf-8")
        self.assertIn("python3 -m unittest discover -s scripts/tests", verify)
        self.assertIn("scripts/suppression_manifest.py|scripts/tests/*)", verify)

    def test_check_sh_does_not_parse_a_ledger_itself(self) -> None:
        script = (manifest.DEFAULT_ROOT / "scripts" / "check.sh").read_text(encoding="utf-8")
        self.assertNotIn("read -r line", script.split("load_baseline()")[1].split("}")[0])
        self.assertIn(
            'suppression_manifest.py" validate "$baseline_file" --form cppcheck-baseline', script
        )


class WithoutOptionsBlockTest(unittest.TestCase):
    def test_the_heading_and_its_body_leave_together(self) -> None:
        document = manifest.parse(NOLINT_TEXT, manifest.NO_LINT_SUPPRESSION)
        rendered = manifest.render(document.without("options:"))
        self.assertNotIn("options:", rendered)
        self.assertNotIn("LineThreshold", rendered)
        self.assertIn("src/metadata/metadata_duckdb.cpp: concurrency-mt-unsafe", rendered)

    def test_only_the_options_section_leaves_the_entries(self) -> None:
        document = manifest.parse(NO_ENTRY_TEXT, manifest.NO_LINT_SUPPRESSION)
        self.assertEqual(manifest.render(document.without("options:")), "")


if __name__ == "__main__":
    unittest.main()
