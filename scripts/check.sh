#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$repo_root"

# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

group=""

usage() {
  case "$group" in
    sanitize) echo "usage: $0 sanitize [asan|ubsan]" >&2 ;;
    tidy) echo "usage: $0 tidy [--configure-build] [--diff-base REVISION]" >&2 ;;
    cppcheck) echo "usage: $0 cppcheck [--write-baseline]" >&2 ;;
    *)
      echo "usage: $0 sanitize [asan|ubsan]" >&2
      echo "usage: $0 tidy [--configure-build] [--diff-base REVISION]" >&2
      echo "usage: $0 cppcheck [--write-baseline]" >&2
      echo "usage: $0 include-cleaner [--configure-build] [--full]" >&2
      echo "usage: $0 leaks [--self-check]" >&2
      ;;
  esac
  exit 2
}

sanitizer_env() {
  local profile="$1"
  cmake -P "$repo_root/cmake/hyleon_sanitizer_env.cmake" --get "$profile" 2>&1
}

report_gate_failure() {
  local gate="$1" stage="$2" status="$3" log="$4"
  echo "$gate: ${stage} failed (exit ${status}); the last 20 log lines follow" >&2
  tail -n 20 "$log" >&2 || true
  exit "$status"
}

sanitize_gate() {
mode="${1:-asan}"
case "$mode" in
  asan | ubsan) ;;
  *)
    usage
    ;;
esac

# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

pin_rust_toolchain_paths "$(rust_pinned_channel "$repo_root" || true)"

log_dir="$repo_root/build/verify"
log="$log_dir/sanitize-$mode-run.log"
mkdir -p "$log_dir"
: >"$log"

report_failure() {
  local stage="$1" status="$2"
  echo "sanitize gate: ${stage} failed (exit ${status}); the last 20 log lines follow" >&2
  tail -n 20 "$log" >&2 || true
  exit "$status"
}

local profile="address"
if [[ "$mode" == "ubsan" ]]; then
  profile="ubsan"
fi
profile_env="$(sanitizer_env "$profile")" || report_failure "resolve the $profile sanitizer environment" "$?"
mapfile -t profile_env <<<"$profile_env"
((${#profile_env[@]} > 0)) || {
  echo "sanitize gate: cmake/hyleon_sanitizer_env.cmake defines no environment for $mode" >&2
  exit 2
}

if ! command -v clang >/dev/null 2>&1 || ! command -v clang++ >/dev/null 2>&1; then
  echo "sanitize gate: clang and clang++ are required for the asan and ubsan presets" >&2
  exit 2
fi
clang --version | head -n 1 >>"$log"

runtime="asan"
if [[ "$mode" == "ubsan" ]]; then
  runtime="ubsan_standalone"
fi
if ! compgen -G "/usr/lib/llvm-*/lib/clang/*/lib/linux/libclang_rt.${runtime}-x86_64.a" >/dev/null 2>&1; then
  clang_major="$(clang -dumpversion | cut -d. -f1)"
  echo "sanitize gate: installing libclang-rt-${clang_major}-dev for the ${mode} runtime" >>"$log"
  apt-get update -qq >>"$log" 2>&1 &&
    apt-get install -y --no-install-recommends "libclang-rt-${clang_major}-dev" >>"$log" 2>&1 ||
    report_failure "install of libclang-rt-${clang_major}-dev" "$?"
fi

cache="$repo_root/build/$mode/CMakeCache.txt"
if [[ -f "$cache" ]]; then
  cached_cxx="$(sed -n 's/^CMAKE_CXX_COMPILER:FILEPATH=//p' "$cache" | head -n 1)"
  if [[ "$cached_cxx" != *clang++ ]]; then
    echo "sanitize gate: discarding build/$mode configured with ${cached_cxx:-an unknown compiler}" >>"$log"
    rm -rf "$repo_root/build/$mode"
  fi
fi

linker_flags=()
{
  if [[ ! -x ./vendor/vcpkg/vcpkg ]]; then
    ensure_vcpkg_binary "$repo_root" vendor/vcpkg || ./vendor/vcpkg/bootstrap-vcpkg.sh
  fi
  read -r -a linker_flags <<<"${HYLEON_CMAKE_LINKER_FLAGS:-}"
  cmake --preset "$mode" \
    -DCMAKE_C_COMPILER_LAUNCHER=sccache \
    -DCMAKE_CXX_COMPILER_LAUNCHER=sccache "${linker_flags[@]}"
} >>"$log" 2>&1 || report_failure "configure of the $mode preset" "$?"

cmake --build "build/$mode" --target hyleon_tests >>"$log" 2>&1 ||
  report_failure "build of hyleon_tests from the $mode preset" "$?"

ctest_hyleon "sanitize gate ($mode)" --preset "$mode" \
  --include "$hyleon_ctest_label_unit" >>"$log" 2>&1 ||
  report_failure "ctest, the unit label under $mode" "$?"
echo "sanitize gate: every suite carrying the unit label passed under $mode (log: ${log#"$repo_root"/})"
}
tidy_gate() {
configure_build=0
diff_base=""
tidy_scope=()
jobs="${HYLEON_TIDY_JOBS:-8}"

while (($# > 0)); do
  case "$1" in
    --configure-build) configure_build=1 ;;
    --diff-base)
      (($# >= 2)) || usage
      diff_base="$2"
      shift
      ;;
    -h | --help) usage ;;
    *) usage ;;
  esac
  shift
done

if [[ -n "$diff_base" ]]; then
  export CI_MERGE_REQUEST_DIFF_BASE_SHA="$diff_base"
fi

if [[ "${HYLEON_TIDY_FULL_ANALYSIS:-0}" == "1" ]]; then
  tidy_scope+=(--full)
  echo "clang-tidy: full-tree analysis requested; the diff base is not consulted." >&2
elif [[ -n "$diff_base" ]] &&
  ! git diff --quiet "$diff_base" HEAD --     scripts/changed_cxx_files.sh scripts/cxx_scope.py scripts/check.sh 2>/dev/null; then
  tidy_scope+=(--full)
  echo "clang-tidy: the scope logic changed, so the whole tree is analyzed." >&2
fi

configured=0

configure_release() {
  local -a linker_flags=()
  if ((configured)); then
    return 0
  fi
  if [[ ! -x ./vendor/vcpkg/vcpkg ]]; then
    if [[ ! -f ./vendor/vcpkg/bootstrap-vcpkg.sh ]]; then
      echo "clang-tidy: build/release needs the release configuration and the vendored vcpkg bootstrap is not checked out (./vendor/vcpkg/bootstrap-vcpkg.sh is missing), so the gate cannot enumerate its translation units; configure build/release in this checkout first." >&2
      return 1
    fi
    ensure_vcpkg_binary "$PWD" vendor/vcpkg || ./vendor/vcpkg/bootstrap-vcpkg.sh || return $?
  fi
  read -r -a linker_flags <<<"${HYLEON_CMAKE_LINKER_FLAGS:-}"
  cmake --preset release \
    -DCMAKE_C_COMPILER_LAUNCHER=sccache \
    -DCMAKE_CXX_COMPILER_LAUNCHER=sccache "${linker_flags[@]}" || return $?
  configured=1
}

require_release_build() {
  local status=0
  configure_release || status=$?
  if ((status != 0)); then
    echo "clang-tidy: configuring the release build exited ${status}, so the gate has no build/release to analyze; failing the gate." >&2
    exit "$status"
  fi
}

list_cxx_files() {
  local output status=0
  output="$(./scripts/changed_cxx_files.sh "$@")" || status=$?
  if ((status == 4)); then
    echo "clang-tidy: the changed C++ files resolve to no translation unit, so the incremental gate has nothing to analyze and cannot report a verdict; it needs build/release/compile_commands.json whose include directories reach the changed headers." >&2
    exit 2
  fi
  if ((status != 0)); then
    echo "changed_cxx_files.sh $* exited ${status}; failing the gate." >&2
    return "$status"
  fi
  printf '%s\n' "$output"
}

inputs_raw=""
inputs_status=0
inputs_raw="$(./scripts/changed_cxx_files.sh tidy --list-inputs "${tidy_scope[@]}")" || inputs_status=$?
if ((inputs_status == 3 || inputs_status == 4)) && ((configure_build)); then
  if ((${#tidy_scope[@]} > 0)); then
    echo "clang-tidy full-tree analysis enumerates every managed C++ translation unit from build/release/compile_commands.json; configuring the release build before enumerating them." >&2
  else
    echo "The changed C++ files resolve through build/release/compile_commands.json; configuring the release build before enumerating them." >&2
  fi
  require_release_build
  inputs_status=0
  inputs_raw="$(list_cxx_files tidy --list-inputs "${tidy_scope[@]}")" || inputs_status=$?
fi
if ((inputs_status != 0)); then
  if ((inputs_status == 4)); then
    echo "clang-tidy: the changed C++ files resolve to no translation unit, so the incremental gate has nothing to analyze and cannot report a verdict; it needs build/release/compile_commands.json whose include directories reach the changed headers." >&2
    exit 2
  fi
  echo "changed_cxx_files.sh tidy --list-inputs exited ${inputs_status}; failing the gate." >&2
  exit "$inputs_status"
fi

inputs=()
if [[ -n "$inputs_raw" ]]; then
  mapfile -t inputs <<<"$inputs_raw"
fi
if ((${#inputs[@]} == 0)); then
  if ((${#tidy_scope[@]} > 0)); then
    echo "clang-tidy: full-tree analysis enumerated no translation unit; failing the gate." >&2
    exit 1
  fi
  echo "No C++ header or source requires clang-tidy: no clang configuration file changed and no managed C++ file changed."
  exit 0
fi

if ((configure_build)); then
  require_release_build
fi

list_status=0
files_raw="$(list_cxx_files tidy "${tidy_scope[@]}")" || list_status=$?
if ((list_status == 3)) && ((${#tidy_scope[@]} == 0)); then
  echo "clang-tidy: no usable diff base on this push; falling back to a full-tree scan." >&2
  tidy_scope+=(--full)
  list_status=0
  files_raw="$(list_cxx_files tidy "${tidy_scope[@]}")" || list_status=$?
fi
((list_status == 0)) || exit "$list_status"
files=()
if [[ -n "$files_raw" ]]; then
  mapfile -t files <<<"$files_raw"
fi
if ((${#files[@]} == 0)); then
  if ((${#tidy_scope[@]} > 0)); then
    echo "clang-tidy: full-tree analysis selected no translation unit; failing the gate." >&2
    exit 1
  fi
  echo "clang-tidy: no translation unit compiles the C++ files changed against ${CI_MERGE_REQUEST_DIFF_BASE_SHA:-HEAD}, so the gate has nothing to analyze and cannot report a verdict; it needs build/release/compile_commands.json with the include directories of the units that compile those headers." >&2
  exit 2
fi

header_filter=()
filter="$(list_cxx_files tidy --header-filter "${tidy_scope[@]}")" || exit "$?"
if [[ -n "$filter" ]]; then
  header_filter=(-header-filter="$filter")
fi

echo "clang-tidy: analyzing ${#files[@]} translation unit(s)"
jobs="$(python3 "$repo_root/scripts/check_tidy.py" memory jobs --requested "$jobs")" || exit 2

trim_paths=()
for candidate in build/cache build/cargo; do
  if [[ -d "$candidate" ]]; then
    trim_paths+=(--path "$candidate")
  fi
done
if ((${#trim_paths[@]} > 0)); then
  python3 "$repo_root/scripts/check_tidy.py" memory trim "${trim_paths[@]}" || true
fi

if [[ -d build/release ]]; then
  find build/release -name cmake_pch.hxx.gch -delete
fi

status=0
run-clang-tidy -p build/release -j "$jobs" -quiet \
  -clang-tidy-binary clang-tidy -warnings-as-errors=* \
  -config-file="$repo_root/scripts/lint/clang-tidy" \
  -extra-arg=-Wno-unknown-warning-option "${header_filter[@]}" "${files[@]}" ||
  status=$?
python3 "$repo_root/scripts/check_tidy.py" memory peak || true
exit "$status"
}

cppcheck_gate() {

readonly config_file="scripts/lint/cppcheck.cfg"
readonly baseline_file="scripts/lint/cppcheck-baseline.txt"
readonly baseline_limit=150
readonly tool="${CPPCHECK:-cppcheck}"
readonly parser="${CPPCHECK_REPORT_PARSER:-$repo_root/scripts/cppcheck_gate.py}"
readonly jobs="${HYLEON_CPPCHECK_JOBS:-8}"

write_baseline=0

while (($# > 0)); do
  case "$1" in
    --write-baseline) write_baseline=1 ;;
    -h | --help) usage ;;
    *) usage ;;
  esac
  shift
done

tool_status=0
(
  require_tool "cppcheck gate" "$tool" python3
) || tool_status=$?
if ((tool_status != 0)); then
  exit "$tool_status"
fi

if [[ ! -f "$config_file" ]]; then
  echo "check.sh: $config_file is missing; the option set is not defined" >&2
  exit 2
fi

if [[ ! -f "$parser" ]]; then
  echo "check.sh: ${parser#"$repo_root"/} is missing; the report parser is not defined" >&2
  exit 2
fi

options=()
while IFS= read -r line || [[ -n "$line" ]]; do
  line="${line#"${line%%[![:space:]]*}"}"
  line="${line%"${line##*[![:space:]]}"}"
  if [[ -z "$line" || "$line" == \#* ]]; then
    continue
  fi
  options+=("$line")
done <"$config_file"

scratch="$(mktemp -d)"
trap 'rm -rf -- "$scratch"' EXIT

declare -A baseline_counts=()
sources=()
test_units=0
skip_note=""

unquote() {
  local value="$1"
  value="${value#\'}"
  value="${value%\'}"
  value="${value#\"}"
  value="${value%\"}"
  printf '%s\n' "$value"
}

is_test_translation_unit() {
  case "$1" in
    */test/*_test.cpp | */test/*_test.cc | */test/*_test.cxx) return 0 ;;
  esac
  return 1
}

select_units() {
  local include_headers="$1"
  local file
  declare -A seen=()

  sources=()
  test_units=0
  skip_note=""
  while IFS= read -r file; do
    file="$(unquote "$file")"
    if [[ "$file" != src/* ]]; then
      continue
    fi
    if [[ ! -f "$file" ]]; then
      continue
    fi
    if [[ -n "${seen[$file]:-}" ]]; then
      continue
    fi
    seen["$file"]=1
    case "$file" in
      *.h | *.hpp)
        if [[ "$include_headers" == "1" ]]; then
          sources+=("$file")
        fi
        ;;
      *.cc | *.cpp | *.cxx)
        if is_test_translation_unit "$file"; then
          test_units=$((test_units + 1))
          continue
        fi
        sources+=("$file")
        ;;
    esac
  done
  if ((test_units > 0)); then
    skip_note="check.sh: skipped ${test_units} test translation unit(s); $tool does not expand the Catch2 macros, and hyleon_tests plus ctest cover these files"
  fi
}

declare -A report_counts=()
declare -A report_messages=()
REPORT_STATUS=0
parse_report() {
  local label="$1" limit="$2"
  local status=0 line rest check key
  shift 2

  report_counts=()
  report_messages=()
  status=0
  python3 "$parser" "$scratch/parsed.sources" --report "$scratch/report" --baseline-limit "$limit" "$@" \
    >"$scratch/parsed" 2>"$scratch/parsed.err" || status=$?
  if ((status != 0 && status != 5 && status != 6)); then
    cat "$scratch/parsed.err" >&2
    echo "check.sh: $label produced a report this gate cannot parse, so it has no verdict on the sources it was given" >&2
    exit 2
  fi
  while IFS= read -r line; do
    if [[ -z "$line" ]]; then
      continue
    fi
    rest="${line#*: }"
    check="${rest%%: *}"
    key="$check:${line%%:*}"
    report_counts["$key"]=$((${report_counts["$key"]:-0} + 1))
    report_messages["$key"]+="${line}"$'\n'
  done <"$scratch/parsed"
  REPORT_STATUS="$status"
}

load_baseline() {
  local -a lines=()
  local entry

  if [[ ! -f "$baseline_file" ]]; then
    echo "check.sh: $baseline_file is missing; the gate cannot compare counts" >&2
    exit 2
  fi
  python3 "$repo_root/scripts/suppression_manifest.py" validate "$baseline_file" --form cppcheck-baseline || exit 2
  mapfile -t lines <"$baseline_file"
  for entry in "${lines[@]}"; do
    if [[ -z "$entry" ]]; then
      continue
    fi
    baseline_counts["$entry"]=$((${baseline_counts["$entry"]:-0} + 1))
  done
}

collect_findings() {
  local label="$1" selection_count="$2"
  local key budget total seen pairs=0 excess=0

  if ((${#report_counts[@]} == 0)); then
    if ((selection_count == 0)); then
      cat "$scratch/parsed.err" >&2
      echo "check.sh: $label selected no analyzable source" >&2
      echo "check.sh: the gate has nothing to scan for baseline $baseline_file" >&2
      exit 2
    fi
    if [[ -n "$skip_note" ]]; then
      echo "$skip_note"
    fi
    echo "check.sh: $label holds no finding in ${selection_count} selected source(s), so it reports nothing over $baseline_file"
    echo "check.sh: the report carried no finding at all; that is read as a clean run only because the selected sources ran"
    return 0
  fi

  for key in "${!report_counts[@]}"; do
    total=${report_counts["$key"]}
    budget=${baseline_counts["$key"]:-0}
    seen=0
    while IFS= read -r line; do
      if [[ -z "$line" ]]; then
        continue
      fi
      seen=$((seen + 1))
      if ((seen <= budget)); then
        continue
      fi
      if ((seen == budget + 1)); then
        pairs=$((pairs + 1))
        excess=$((excess + total - budget))
      fi
      echo "$line"
    done <<<"${report_messages["$key"]}"
  done

  if ((pairs > 0)); then
    echo "check.sh: $excess finding(s) over $baseline_file in $pairs check/file pair(s)" >&2
    return 1
  fi
  echo "check.sh: no finding over $baseline_file in ${#report_counts[@]} check/file pair(s)"
  return 0
}

run_tool() {
  local label="$1"
  local template="$2"
  local status=0

  if ((${#sources[@]} > 0)); then
    : >"$scratch/report"
    printf '%s\n' "${sources[@]}" >"$scratch/parsed.sources"
    status=0
    "$tool" "${options[@]}" --quiet -j "$jobs" --template="$template" \
      "${sources[@]}" >"$scratch/report" 2>&1 || status=$?
    if [[ "$template" == *"{severity}"* ]]; then
      parse_report "$label" "$baseline_limit" --baseline
    else
      parse_report "$label" "$baseline_limit"
    fi
  fi
  if ((REPORT_STATUS == 6)); then
    echo "check.sh: $tool reports more than $baseline_limit finding(s) on $label" >&2
    echo "check.sh: tighten ${config_file} instead of growing the baseline" >&2
    exit 6
  fi
  if ((status != 0 && status != 1)); then
    cat "$scratch/report" >&2
    echo "check.sh: $tool exited $status on $label and reported no finding, so the report names no source of this run" >&2
    echo "check.sh: that is the tool stopping, not a clean tree" >&2
    exit 2
  fi
  if ((REPORT_STATUS == 5 && status == 0 && ${#sources[@]} > 0)); then
    echo "check.sh: $tool exited 0 on $label with no findings" >&2
  fi
  if ((status == 0)) && ((${#report_counts[@]} > 0)); then
    echo "check.sh: $tool exited 0 on $label while its report carries ${#report_counts[@]} finding(s); $config_file defines --error-exitcode, so the tool did not run as configured" >&2
    exit 2
  fi
}


if ((!write_baseline)); then
  load_baseline
fi

python3 scripts/check_suppressions.py cppcheck

if ((write_baseline)); then
  select_units 1 < <(git ls-files -- src)
  if ((${#sources[@]} == 0)); then
    echo "check.sh: the full-tree selection under src/ is empty, so there is nothing to baseline" >&2
    exit 2
  fi
  echo "check.sh: baselining ${#sources[@]} file(s) under src/, every translation unit the full scan reads"
  if [[ -n "$skip_note" ]]; then
    echo "$skip_note"
  fi
  run_tool "the baseline write" '{id}:{file}:{line}:{severity}:{message}'
  if ((${#report_counts[@]} > baseline_limit)); then
    echo "check.sh: $tool reports ${#report_counts[@]} findings, over the ${baseline_limit}-finding baseline limit; tighten ${config_file} instead of growing the baseline:" >&2
    for key in "${!report_counts[@]}"; do
      printf '%s %d\n' "${key%%:*}" "${report_counts["$key"]}"
    done | LC_ALL=C sort >&2
    exit 1
  fi
  : >"$baseline_file"
  for key in "${!report_counts[@]}"; do
    for ((i = 0; i < report_counts["$key"]; i++)); do
      printf '%s\n' "$key"
    done
  done | LC_ALL=C sort >"$baseline_file"
  echo "check.sh: wrote $(wc -l <"$baseline_file") finding(s) to $baseline_file"
  exit 0
fi

run_full_tree_scan() {
  local reason="$1"

  if ! ./scripts/changed_cxx_files.sh tidy --list-inputs --full >"$scratch/units" 2>"$scratch/units.err"; then
    cat "$scratch/units.err" >&2
    echo "check.sh: the compile units behind $reason could not be listed, so the gate cannot report a verdict" >&2
    exit 2
  fi
  select_units 0 < <(cat "$scratch/units"; git ls-files -- src)
  if ((${#sources[@]} == 0)); then
    echo "check.sh: the full-tree selection under src/ is empty; configure build/release" >&2
    exit 2
  fi
  if [[ -n "$skip_note" ]]; then
    echo "$skip_note"
  fi

  echo "check.sh: analyzing ${#sources[@]} translation unit(s), every compile unit plus every tracked src/ translation unit, $reason"
  run_tool "the full src/ scan" '{id}:{file}:{line}'
  collect_findings "the full src/ scan" "${#sources[@]}"
}

if ! diff_base_resolve; then
  echo "check.sh: no usable diff base; analyzing every src/ C++ source instead of skipping the gate" >&2
  diff_base_report_attempts
  run_full_tree_scan "because no usable diff base was found"
  exit
fi

if diff_base_path_changed "$config_file"; then
  run_full_tree_scan "because $config_file changed in ${diff_base:0:12}..${CI_COMMIT_SHA:-HEAD}"
  exit
fi

changed_count=0
if ! ./scripts/changed_cxx_files.sh tidy --list-sources >"$scratch/inputs" 2>"$scratch/inputs.err"; then
  : >"$scratch/inputs"
fi
while IFS= read -r file || [[ -n "$file" ]]; do
  changed_count=$((changed_count + 1))
done < <(git diff --name-only "$diff_base" "${CI_COMMIT_SHA:-HEAD}" -- src 2>/dev/null || true)

select_units 0 <"$scratch/inputs"

if ((${#sources[@]} == 0)); then
  if ((changed_count == 0)); then
    echo "check.sh: no changed C++ file against ${diff_base:0:12}..${CI_COMMIT_SHA:-HEAD}"
    exit 0
  fi
  if ((test_units > 0)); then
    echo "check.sh: the ${changed_count} changed C++ file(s) are ${test_units} test translation unit(s) under src/"
    echo "check.sh: $tool cannot analyze those, so nothing is left to scan"
  else
    echo "check.sh: none of the ${changed_count} changed C++ source(s) under src/ is a translation unit"
    echo "check.sh: $tool reads translation units and the headers they include, so a header-only change" >&2
    echo "check.sh: reaches it only through an includer, and no includer is one of the changed sources" >&2
    echo "check.sh: the incremental scope is empty, so the gate has no verdict on this diff and does not pass it" >&2
    if ((changed_count > 0)); then
      exit 2
    fi
  fi
  exit 0
fi

if [[ -n "$skip_note" ]]; then
  echo "$skip_note"
fi
echo "check.sh: analyzing ${#sources[@]} changed translation unit(s), every C++ source the diff changes"
run_tool "the changed translation units" '{id}:{file}:{line}'
collect_findings "the changed translation units" "${#sources[@]}"
}


coverage_gate() {
  case "${1:-}" in
    collect)
      local build_dir="$repo_root/build/release" report_dir="$repo_root/build/coverage"
      if [[ ! -d "$build_dir" ]]; then
        echo "No coverage build directory at ${build_dir}." >&2
        exit 1
      fi
      local first_gcda_file
      first_gcda_file="$(find "$build_dir" -name '*.gcda' -print -quit)"
      if [[ -z "$first_gcda_file" ]]; then
        echo "No .gcda files under ${build_dir}; build and run the test targets first." >&2
        exit 1
      fi
      if ! command -v gcovr >/dev/null 2>&1; then
        echo "gcovr is required to collect coverage." >&2
        exit 1
      fi
      mkdir -p "$report_dir"
      local manifest="$build_dir/coverage-object-dirs.txt"
      local -a search_paths=()
      if [[ -f "$manifest" ]]; then
        local dir
        while IFS= read -r dir; do
          if [[ -n "$dir" && -d "$dir" ]]; then
            search_paths+=("$dir")
          fi
        done <"$manifest"
        if ((${#search_paths[@]} == 0)); then
          echo "No instrumented object directory from ${manifest} exists in ${build_dir}." >&2
          exit 1
        fi
      fi
      (
        cd "$build_dir"
        gcovr --root "$repo_root" --filter "${repo_root}/src/"           --exclude '.*/src/[^/]+/test/.*'           --cobertura "${report_dir}/cobertura.xml"           -j "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"           --gcov-ignore-parse-errors negative_hits.warn_once_per_file           --print-summary ${search_paths[@]+"${search_paths[@]}"}
      )
      ;;
    check)
      if [[ ! -f "$repo_root/scripts/check_coverage.py" ]]; then
        echo "check.sh: coverage check needs scripts/check_coverage.py, which is not in the tree" >&2
        exit 2
      fi
      python3 "$repo_root/scripts/check_coverage.py"
      ;;
    *)
      echo "usage: check.sh coverage <collect|check>" >&2
      exit 2
      ;;
  esac
}

include_cleaner_gate() {
  local configure_build=0 full=0
  while (($# > 0)); do
    case "$1" in
      --configure-build) configure_build=1 ;;
      --full) full=1 ;;
      -h | --help) usage ;;
      *) echo "check.sh include-cleaner: unknown argument: $1" >&2; exit 2 ;;
    esac
    shift
  done
  tool_status=0
  require_tool "include-cleaner gate" clang-tidy || tool_status=$?
  if ((tool_status != 0)); then
    exit "$tool_status"
  fi
  if [[ ! -f build/release/compile_commands.json ]]; then
    if ((configure_build)); then
      cmake --preset release || exit $?
    else
      echo "include-cleaner gate: build/release/compile_commands.json is missing; configure the release preset or pass --configure-build" >&2
      exit 2
    fi
  fi
  local -a list_args=(--list-sources)
  if ((full)); then
    list_args+=(--full)
  fi
  local -a sources=()
  while IFS= read -r source; do
    case "$source" in
      "$repo_root/vendor/"*) continue ;;
    esac
    sources+=("$source")
  done < <(./scripts/changed_cxx_files.sh tidy "${list_args[@]}")
  if ((${#sources[@]} == 0)); then
    echo "include-cleaner: no C++ source to analyze; this gate has no verdict on an empty scope" >&2
    return 2
  fi
  if [[ -d build/release ]]; then
    find build/release -name cmake_pch.hxx.gch -delete
  fi
  echo "include-cleaner: analyzing ${#sources[@]} translation unit(s)"
  clang-tidy -p build/release --checks='-*,misc-include-cleaner' --warnings-as-errors='*' --quiet     -extra-arg=-Wno-unknown-warning-option     --config="{CheckOptions: {misc-include-cleaner.IgnoreHeaders: '.*(duckdb|vendor|arrow|libavcodec|libavformat|libavutil|libswscale|toml[+][+])/.*'}}"     "${sources[@]}"
}

leaks_gate() {
  local self_check=0
  while (($# > 0)); do
    case "$1" in
      --self-check) self_check=1 ;;
      -h | --help) usage ;;
      *)
        echo "check.sh leaks: unexpected argument: $1" >&2
        exit 2
        ;;
    esac
    shift
  done

  local profile="address"
  local build_dir="$repo_root/build/asan-leaks"
  local log_dir="$repo_root/build/verify"
  local stamp log
  stamp="$(date -u +%Y%m%dT%H%M%SZ)"
  log="$log_dir/leaks-$stamp.log"
  mkdir -p "$log_dir"
  : >"$log"

  local profile_env
  profile_env="$(sanitizer_env "$profile")" ||
    report_gate_failure "leaks gate" "resolve the $profile sanitizer environment" "$?" "$log"
  local -a env_pairs=()
  mapfile -t env_pairs <<<"$profile_env"
  ((${#env_pairs[@]} > 0)) || {
    echo "leaks gate: cmake/hyleon_sanitizer_env.cmake defines no environment for $profile" >&2
    exit 2
  }
  printf '%s\n' "profile=$profile" "build_dir=${build_dir#"$repo_root"/}" "${env_pairs[@]}" >>"$log"

  if ((self_check)); then
    leaks_self_check "$log" "${env_pairs[@]}"
    return $?
  fi

  if ! command -v clang++ >/dev/null 2>&1; then
    echo "leaks gate: clang++ is required for the asan preset" >&2
    exit 2
  fi

  cmake --preset asan -B "$build_dir" >>"$log" 2>&1 ||
    report_gate_failure "leaks gate" "configure of the asan preset into ${build_dir#"$repo_root"/}" "$?" "$log"
  printf '%s\n' '--- configure done ---' >>"$log"

  cmake --build "$build_dir" --target hyleon_server hyleon_tests >>"$log" 2>&1 ||
    report_gate_failure "leaks gate" "build of hyleon_server and hyleon_tests" "$?" "$log"
  printf '%s\n' '--- build done ---' >>"$log"

  local -a leak_ctest_args=(--extra-ctest-arg --output-on-failure)
  if [[ -n "${HYLEON_LEAKS_FILTER:-}" ]]; then
    leak_ctest_args+=(--extra-ctest-arg -R --extra-ctest-arg "$HYLEON_LEAKS_FILTER")
  fi
  if [[ -n "${HYLEON_LEAKS_TIMEOUT:-}" ]]; then
    leak_ctest_args+=(--extra-ctest-arg --timeout --extra-ctest-arg "$HYLEON_LEAKS_TIMEOUT")
  fi
  set +e
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest_hyleon "leaks gate" -d "$build_dir" \
    "${leak_ctest_args[@]}" 2>&1 | tee -a "$log"
  ctest_status=${PIPESTATUS[0]}
  set -e
  if ((ctest_status != 0)); then
    report_gate_failure "leaks gate" "ctest over every suite" "$ctest_status" "$log"
  fi

  echo "leaks gate: every suite reported no leak under $profile (log: ${log#"$repo_root"/})"
}

leaks_self_check() {
  local log="$1"
  shift
  local -a env_pairs=("$@")
  local probe_dir="$repo_root/build/verify/leaks-self-check"
  rm -rf "$probe_dir"
  mkdir -p "$probe_dir"

  local failures=0
  printf '#include <cstdlib>\nint main() { void* leaked = std::malloc(4096); leaked = nullptr; return leaked != nullptr; }\n' \
    >"$probe_dir/leaky.cpp"
  printf 'int main() { return 0; }\n' >"$probe_dir/clean.cpp"

  clang++ -fsanitize=address -g -O0 -o "$probe_dir/leaky" "$probe_dir/leaky.cpp" >>"$log" 2>&1 ||
    { echo "leaks self-check: cannot link the leaky probe" >&2; return 2; }
  clang++ -fsanitize=address -g -O0 -o "$probe_dir/clean" "$probe_dir/clean.cpp" >>"$log" 2>&1 ||
    { echo "leaks self-check: cannot link the clean probe" >&2; return 2; }

  local leaky_run="$probe_dir/leaky.log" clean_run="$probe_dir/clean.log"
  local status=0
  env "${env_pairs[@]}" "$probe_dir/leaky" >"$leaky_run" 2>&1 && status=0 || status=$?
  cat "$leaky_run" >>"$log"
  if ((status == 0)) || ! grep -q "LeakSanitizer: detected memory leaks" "$leaky_run"; then
    echo "leaks self-check: FAIL - a 4 KiB leak exited $status without a LeakSanitizer report; the gate environment does not enforce leaks" >&2
    failures=$((failures + 1))
  else
    echo "leaks self-check: ok - the deliberate leak exits $status with a LeakSanitizer report"
  fi

  local clean_status=0
  env "${env_pairs[@]}" "$probe_dir/clean" >"$clean_run" 2>&1 && clean_status=0 || clean_status=$?
  cat "$clean_run" >>"$log"
  if ((clean_status != 0)); then
    echo "leaks self-check: FAIL - a program without a leak exits $clean_status" >&2
    failures=$((failures + 1))
  else
    echo "leaks self-check: ok - a program without a leak exits 0"
  fi

  rm -rf "$probe_dir"
  if ((failures > 0)); then
    echo "leaks self-check: ${failures} check(s) failed (log: ${log#"$repo_root"/})" >&2
    return 1
  fi
  echo "leaks self-check: the gate environment reports leaks and passes clean runs (log: ${log#"$repo_root"/})"
  return 0
}

if (($# == 0)); then
  usage
fi

group="$1"
shift
case "$group" in
  sanitize) sanitize_gate "$@" ;;
  tidy) tidy_gate "$@" ;;
  cppcheck) cppcheck_gate "$@" ;;
  coverage) coverage_gate "$@" ;;
  include-cleaner) include_cleaner_gate "$@" ;;
  leaks) leaks_gate "$@" ;;
  -h | --help) usage ;;
  *) usage ;;
esac
