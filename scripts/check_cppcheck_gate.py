"""Exercise the cppcheck gate verdict for input shapes no real source produces.

Every case builds a throwaway repository whose scripts/ points back at this
checkout's scripts, records one diff, and puts a stub cppcheck on PATH that
answers with the case's report instead of reading anything. The verdict of
scripts/check.sh cppcheck is then a function of that report alone, which is what
the three gate defects of HYLEON-935 were about: a header-only change read as a
pass, a missing tool read as a pass, and a baseline written from a source set
that no scan uses.

usage: check_cppcheck_gate.py [--check-sh PATH]

Exit status is 0 when every case gets the verdict it asserts, 1 otherwise.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

STUB = """#!/usr/bin/env python3
import os
import sys

args = sys.argv[1:]
mode = os.environ.get("STUB_CPPCHECK_MODE", "clean")
report = os.environ.get("STUB_CPPCHECK_REPORT", "")
enabled = any(a.startswith("--enable") for a in args)
if mode == "missing":
    sys.exit(127)
if mode == "report" and os.path.isfile(report):
    with open(report, encoding="utf-8") as handle:
        sys.stdout.write(handle.read())
    sys.exit(int(os.environ.get("STUB_CPPCHECK_STATUS", "1")))
if mode == "crash":
    sys.stderr.write("cppcheck: error: too many configs, giving up on this source" + chr(10))
    sys.exit(1)
if enabled and "--error-exitcode=1" in args:
    sys.exit(0)
sys.exit(0)
"""

FILES = {
    "src/clean/keep.cpp": "int f(int x) { return x; }\n",
    "src/unit/a.cpp": "int g() { return 1; }\n",
    "src/unit/b.cpp": "int h() { return 2; }\n",
    "src/unit/hdr.hpp": "int inline_k() { return 3; }\n",
    "src/unit/test/a_test.cpp": "int t() { return 4; }\n",
    "src/other/c.hpp": "int other() { return 5; }\n",
    "scripts/check.sh": None,
    "scripts/lib.sh": None,
    "scripts/changed_cxx_files.sh": None,
    "scripts/cppcheck_gate.py": None,
    "scripts/gate_cli.py": None,
    "scripts/cxx_scope.py": None,
    "scripts/suppression_manifest.py": None,
    "scripts/check_suppressions.py": "#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n",
}

HEADER_DIFF = {"src/unit/hdr.hpp": "+int probe();\n"}
SOURCE_DIFF = {"src/unit/a.cpp": "+int probe();\n"}
TEST_DIFF = {"src/unit/test/a_test.cpp": "+int probe();\n"}

CLEAN_REPORT = ""
HEADER_FINDING = "unknownMacro:src/unit/hdr.hpp:3:error:There is an unknown macro here.\n"
NORMAL_FINDING = "unknownMacro:src/unit/a.cpp:7:error:There is an unknown macro here.\n"
TEST_FINDING = "syntaxError:src/unit/test/a_test.cpp:9:error:Failed to parse this source file.\n"
FOREIGN_FINDING = "unknownMacro:src/elsewhere/x.cpp:1:error:There is an unknown macro here.\n"


def case(name, expected, detail, report="", baseline=None, **fields):
    return dict(
        name=name, expected=expected, detail=detail, report=report, baseline=baseline, **fields
    )


CASES = [
    case(
        "incremental header-only clean report",
        2,
        "zero units in scope is not a pass",
        diff=HEADER_DIFF,
    ),
    case(
        "incremental header-only report",
        2,
        "the report names a header no selected unit includes",
        HEADER_FINDING,
        diff=HEADER_DIFF,
    ),
    case(
        "incremental normal report over baseline",
        1,
        "one finding the baseline does not budget",
        NORMAL_FINDING,
        diff=SOURCE_DIFF,
    ),
    case(
        "incremental normal report with line zero",
        1,
        "line 0 is still a finding",
        NORMAL_FINDING.replace(":7:", ":0:"),
        diff=SOURCE_DIFF,
    ),
    case(
        "incremental test translation unit only",
        0,
        "test units stay out of the scan",
        TEST_FINDING,
        diff=TEST_DIFF,
    ),
    case(
        "incremental report about another tree",
        2,
        "a path outside the analyzed set is not this run",
        FOREIGN_FINDING,
        diff=SOURCE_DIFF,
    ),
    case(
        "incremental tool crash without a finding",
        2,
        "a non-zero exit and no finding is the tool stopping",
        diff=SOURCE_DIFF,
        mode="crash",
    ),
    case(
        "incremental missing tool",
        2,
        "a gate that cannot run must not report success",
        diff=SOURCE_DIFF,
        mode="missing",
    ),
    case(
        "incremental no changed file", 0, "nothing changed is the one honest empty scope", diff={}
    ),
    case(
        "empty report",
        0,
        "a clean report carries no finding and the sources ran",
        baseline=[],
        argument=["--write-baseline"],
    ),
    case(
        "header-only report",
        0,
        "a header finding reaches the baseline",
        HEADER_FINDING,
        baseline=["unknownMacro:src/unit/hdr.hpp"],
        argument=["--write-baseline"],
    ),
    case(
        "normal report",
        0,
        "the ordinary finding shape keeps its key",
        NORMAL_FINDING,
        baseline=["unknownMacro:src/unit/a.cpp"],
        argument=["--write-baseline"],
    ),
    case(
        "baseline over the limit",
        6,
        "the limit counts parsed findings",
        NORMAL_FINDING,
        argument=["--write-baseline"],
        over_limits=True,
    ),
    case(
        "missing tool on the baseline path",
        2,
        "the same missing-tool disposition",
        argument=["--write-baseline"],
        mode="missing",
    ),
]


def commit(repo, message):
    return git(
        repo,
        "-c",
        "user.name=gate",
        "-c",
        "user.email=gate@example.invalid",
        "commit",
        "-q",
        "--allow-empty",
        "-m",
        message,
    )


def git(repo, *arguments):
    return subprocess.run(
        ["git", "-C", str(repo), *arguments],
        check=True,
        capture_output=True,
        text=True,
        env=environment(),
    )


def environment(**extra):
    clean = {
        key: value for key, value in os.environ.items() if not key.startswith(("CI_", "STUB_"))
    }
    clean.update(extra)
    return clean


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    if text.startswith("#!"):
        path.chmod(0o755)


def build_repo(root, scripts, case):
    (root / "scripts").mkdir(parents=True, exist_ok=True)
    for relative, body in FILES.items():
        if body is None:
            shutil.copy2(scripts / Path(relative).name, root / relative)
            (root / relative).chmod(0o755)
        else:
            write(root / relative, body)
    write(root / "scripts/lint/cppcheck.cfg", "--enable=warning\n--error-exitcode=1\n")
    write(root / "scripts/lint/cppcheck-baseline.txt", case.get("pre_baseline", ""))
    write(root / "bin" / "cppcheck", STUB)
    git(root, "init", "-q")
    git(root, "add", "-A")
    commit(root, "base")
    return root


OVER_LIMIT_PARSER = """#!/usr/bin/env python3
import sys

print("cppcheck gate: 151 findings, over the 150-finding baseline limit", file=sys.stderr)
sys.exit(6)
"""


def run_gate(root, scratch, index, case, base, head):
    report = scratch / f"report{index}.txt"
    report.write_text(case["report"], encoding="utf-8")
    path_prefix = [str(root / "bin")]
    default_parser = root / "scripts" / "cppcheck_gate.py"
    over_parser = root / "over" / "cppcheck_gate.py"
    if case.get("over_limits"):
        write(over_parser, OVER_LIMIT_PARSER)
    return subprocess.run(
        ["bash", str(root / "scripts" / "check.sh"), "cppcheck", *case.get("argument", [])],
        cwd=root,
        capture_output=True,
        text=True,
        env=environment(
            PATH=os.pathsep.join(path_prefix) + os.pathsep + os.environ.get("PATH", ""),
            CPPCHECK_REPORT_PARSER=(
                str(over_parser) if case.get("over_limits") else default_parser
            ),
            CI_MERGE_REQUEST_DIFF_BASE_SHA=base,
            CI_COMMIT_SHA=head,
            STUB_CPPCHECK_MODE=case.get("mode") or "report",
            STUB_CPPCHECK_REPORT=str(report),
        ),
    )


def written_baseline(root):
    return sorted(
        (root / "scripts/lint/cppcheck-baseline.txt").read_text(encoding="utf-8").split()
    )


def run_case(scripts, case, index, scratch):
    root = scratch / f"repo{index}"
    build_repo(root, scripts, case)
    base = git(root, "rev-parse", "HEAD").stdout.strip()
    for relative, patch in case.get("diff", {}).items():
        with (root / relative).open("a", encoding="utf-8") as handle:
            handle.write(patch)
    git(root, "add", "-A")
    commit(root, "change")
    head = git(root, "rev-parse", "HEAD").stdout.strip()
    return run_gate(root, scratch, index, case, base, head), written_baseline(root)


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--check-sh", default=str(Path(__file__).resolve().parent / "check.sh"))
    arguments = parser.parse_args()
    scripts = Path(arguments.check_sh).resolve().parent

    failures = 0
    scratch = Path(tempfile.mkdtemp(prefix="cppcheck-gate-"))
    try:
        for index, case in enumerate(CASES):
            result, baseline = run_case(scripts, case, index, scratch)
            expected = case["expected"]
            verdict = "PASS" if result.returncode == expected else "FAIL"
            print(
                f"{verdict} {case['name']}: exit {result.returncode}, expected {expected} ({case['detail']})"
            )
            if case["baseline"] is not None and case["baseline"] != baseline:
                verdict = "FAIL"
                print(f"{verdict} {case['name']}: baseline {baseline}, expected {case['baseline']}")
            if result.returncode != expected or (
                case["baseline"] is not None and case["baseline"] != baseline
            ):
                failures += 1
                for stream in (result.stdout, result.stderr):
                    if stream.strip():
                        print(stream.rstrip())
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    print(f"{len(CASES) - failures}/{len(CASES)} case(s) verdict as asserted")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
