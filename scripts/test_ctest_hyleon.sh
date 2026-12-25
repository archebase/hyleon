#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$repo_root"

# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

failures=0
checks=0

check() {
  local name="$1" expected="$2" actual="$3"
  checks=$((checks + 1))
  if [[ "$expected" == "$actual" ]]; then
    echo "ok   - $name"
  else
    echo "FAIL - $name (expected ${expected}, got ${actual})" >&2
    failures=$((failures + 1))
  fi
}

fixture="$(mktemp -d)"
trap 'rm -rf "$fixture"' EXIT

make_fixture() {
  local dir="$1"
  mkdir -p "$dir/src"
  cat >"$dir/src/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.28)
project(ctest_hyleon_fixture NONE)
enable_testing()
add_test(NAME unit_alpha COMMAND ${CMAKE_COMMAND} -E echo alpha)
set_tests_properties(unit_alpha PROPERTIES LABELS unit)
add_test(NAME integ_beta COMMAND ${CMAKE_COMMAND} -E echo beta)
set_tests_properties(integ_beta PROPERTIES LABELS integration)
add_test(NAME plan_gamma COMMAND ${CMAKE_COMMAND} -E echo gamma)
set_tests_properties(plan_gamma PROPERTIES LABELS "integration;plan")
CMAKE
  cat >"$dir/src/CMakePresets.json" <<'JSON'
{
  "version": 6,
  "configurePresets": [
    { "name": "fixture", "generator": "Ninja", "binaryDir": "${sourceDir}/build" }
  ],
  "testPresets": [
    { "name": "fixture", "configurePreset": "fixture" }
  ]
}
JSON
  cmake -S "$dir/src" -B "$dir/src/build" >/dev/null
}

make_fixture "$fixture"

run_and_capture() {
  set +e
  (cd "$fixture/src" && "$@") >"$fixture/stdout" 2>"$fixture/stderr"
  local status=$?
  set -e
  printf '%s' "$status"
}

echo "== ctest_hyleon selects a real, non-empty group =="
status="$(run_and_capture ctest_hyleon "unit test" --preset fixture --include unit)"
check "the unit group exits 0" 0 "$status"
check "the unit group runs its one case" 1 "$(grep -c 'selects 1 test' "$fixture/stdout")"

echo "== ctest_hyleon refuses a label filter that selects nothing =="
status="$(run_and_capture ctest_hyleon "empty test" --preset fixture --include plan --exclude plan)"
check "an empty selection returns 2, never 0" 2 "$status"
check "the empty selection names the gate in stderr" 1 "$(grep -c 'empty test' "$fixture/stderr")"
check "the empty selection names the label filter in stderr" 1 "$(grep -cF -- '-L plan' "$fixture/stderr")"
check "the empty selection reports zero tests" 1 "$(grep -c 'selects 0 tests' "$fixture/stderr")"

echo "== ctest_hyleon rejects a label no CMake target registers =="
status="$(run_and_capture ctest_hyleon "bogus test" --preset fixture --include bench)"
check "an unregistered label returns 2" 2 "$status"
check "an unregistered label is named in stderr" 1 "$(grep -c 'bench is not a CTest label' "$fixture/stderr")"

echo "== the plan case is reachable, and the integration group can exclude it =="
status="$(run_and_capture ctest_hyleon "plan test" --preset fixture --include plan)"
check "the plan label selects its case" 0 "$status"
check "the plan label selects exactly one case" 1 "$(grep -c 'selects 1 test' "$fixture/stdout")"
status="$(run_and_capture ctest_hyleon "integration minus plan" --preset fixture \
  --include integration --exclude plan)"
check "integration minus plan exits 0" 0 "$status"
check "integration minus plan keeps only the integration case" 1 \
  "$(grep -c 'selects 1 test' "$fixture/stdout")"

echo "== a passing non-empty selection keeps the CTest status =="
status="$(run_and_capture ctest_hyleon "nonempty" --preset fixture --include unit --extra-ctest-arg --output-on-failure)"
check "a passing non-empty selection returns 0" 0 "$status"

echo "== the repository registers every label the entry point names =="
for label in "${hyleon_ctest_known_labels[@]}"; do
  checks=$((checks + 1))
  if grep -rqE "LABELS.*\\b${label}\\b" cmake/; then
    echo "ok   - ${label} is a label CMake registers"
  else
    echo "FAIL - ${label} is named by ctest_hyleon but no CMake target registers it" >&2
    failures=$((failures + 1))
  fi
done

echo "== the sanitize and leaks gates run through the same entry point =="
bare_ctest_calls() {
  (($# == 0)) && return 0
  grep -nE '(^|[^-_[:alnum:]])ctest[[:space:]]+(-[a-zA-Z]|--)' "$@" || true
}
check "check.sh calls no ctest outside ctest_hyleon" "" "$(bare_ctest_calls scripts/check.sh)"
check "verify.sh calls no ctest outside ctest_hyleon" "" "$(bare_ctest_calls scripts/verify.sh)"
check "the leaks gate keeps detect_leaks on" 1 \
  "$(grep -c 'ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest_hyleon' scripts/check.sh)"

echo "== the JUnit argument is one Catch2 2.13.7 accepts =="
check "hyleon_tests.cmake no longer passes --output-junit" 0 \
  "$(grep -c -- '--output-junit' cmake/hyleon_tests.cmake || true)"
check "hyleon_tests.cmake asks for the junit reporter" 1 \
  "$(grep -c -- '-r junit -o' cmake/hyleon_tests.cmake)"
check "the junit reporter arguments reach the Catch2 binary, not ctest" 0 \
  "$(grep -c 'CMAKE_CTEST_COMMAND.*junit' cmake/hyleon_tests.cmake || true)"
check "the hyleon_test_ target passes ctest no unknown option" 0 \
  "$(grep -c 'CMAKE_CTEST_COMMAND.*-r junit' cmake/hyleon_tests.cmake || true)"

echo "== every test preset refuses an empty selection =="
check "all six test presets inherit noTestsAction=error" "ok" \
  "$(python3 - "$repo_root" <<'PY'
import json, sys
presets = json.load(open(sys.argv[1] + "/CMakePresets.json"))
tests = {p["name"]: p for p in presets["testPresets"]}
visible = [p for p in presets["testPresets"] if not p.get("hidden")]


def resolved(name, seen=None):
    seen = seen or set()
    if name in seen or name not in tests:
        return {}
    seen.add(name)
    preset = tests[name]
    merged = dict(resolved(preset.get("inherits", ""), seen)) if preset.get("inherits") else {}
    merged.update(preset)
    return merged


bad = [p["name"] for p in visible if resolved(p["name"]).get("execution", {}).get("noTestsAction") != "error"]
print("ok" if visible and not bad else "bad:" + ",".join(bad))
PY
)"

echo
if ((failures > 0)); then
  echo "ctest_hyleon regression: ${failures} of ${checks} checks failed" >&2
  exit 1
fi
echo "ctest_hyleon regression: all ${checks} checks passed"
