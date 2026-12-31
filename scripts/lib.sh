#!/usr/bin/env bash

hyleon_vendor_reference_root="${HYLEON_SUBMODULE_REFERENCE_ROOT:-/opt/vendor}"

hyleon_build_preset() {
  printf '%s\n' "${HYLEON_BUILD_PRESET:-release}"
}

hyleon_build_dir() {
  printf '%s\n' "build/$(hyleon_build_preset)"
}

rust_pinned_channel() {
  local repo_root="${1:-}"
  local toolchain_file="$repo_root/src/physical_ai/lance/rust-toolchain.toml"
  local channel
  [[ -n "$repo_root" && -f "$toolchain_file" ]] || return 1
  channel="$(sed -n 's/^channel = "\(.*\)"/\1/p' "$toolchain_file" | head -n 1)"
  [[ -n "$channel" ]] || return 1
  printf '%s\n' "$channel"
}

pin_rust_toolchain_paths() {
  local channel="$1"
  local toolchain_bin="/usr/local/rustup/toolchains/${channel}-x86_64-unknown-linux-gnu/bin"

  [[ -x "$toolchain_bin/cargo" ]] || return 0
  export RUSTUP_TOOLCHAIN="$channel"
  export PATH="$toolchain_bin:$PATH"
  export RUSTC="$toolchain_bin/rustc"
}


ensure_vcpkg_binary() {
  local repo_dir="$1"
  local name="${2:-vendor/vcpkg}"
  local image_binary="$hyleon_vendor_reference_root/$name/vcpkg"

  [[ -x "$repo_dir/$name/vcpkg" ]] && return 0
  [[ -f "$repo_dir/$name/bootstrap-vcpkg.sh" ]] || return 1
  [[ -x "$image_binary" ]] || return 1
  cp -a "$image_binary" "$repo_dir/$name/vcpkg"
}


diff_base=""
diff_base_source=""
diff_base_attempts=()

resolve_diff_base() {
  local source candidate revision head ref
  diff_base=""
  diff_base_source=""
  diff_base_attempts=()
  head="$(git rev-parse HEAD 2>/dev/null || printf 'HEAD')"
  for source in GITHUB_BASE_SHA CI_MERGE_REQUEST_DIFF_BASE_SHA CI_COMMIT_BEFORE_SHA; do
    candidate="$(printenv "$source" 2>/dev/null || true)"
    if [[ -z "$candidate" || "$candidate" =~ ^0+$ ]]; then
      diff_base_attempts+=("${source}=<unset>")
      continue
    fi
    if ! revision="$(git rev-parse --verify --quiet "${candidate}^{commit}" 2>/dev/null)"; then
      diff_base_attempts+=("${source}=${candidate} (absent from this checkout)")
      continue
    fi
    if [[ "$revision" == "$head" ]]; then
      diff_base_attempts+=("${source}=${candidate} (equals HEAD)")
      continue
    fi
    diff_base="$revision"
    diff_base_source="$source"
    diff_base_attempts+=("${source}=${candidate}")
    return 0
  done
  for ref in origin/main main; do
    git rev-parse --verify --quiet "${ref}^{commit}" >/dev/null 2>&1 || continue
    revision="$(git merge-base HEAD "$ref" 2>/dev/null || true)"
    if [[ -z "$revision" ]]; then
      diff_base_attempts+=("merge-base HEAD ${ref}=<none>")
      continue
    fi
    if [[ "$revision" == "$head" ]]; then
      diff_base_attempts+=("merge-base HEAD ${ref}=${revision} (equals HEAD)")
      continue
    fi
    diff_base="$revision"
    diff_base_source="merge-base HEAD ${ref}"
    diff_base_attempts+=("merge-base HEAD ${ref}=${revision}")
    return 0
  done
  return 1
}

diff_base_resolve() {
  resolve_diff_base
}

diff_base_report_attempts() {
  ((${#diff_base_attempts[@]} > 0)) || return 0
  printf '  %s\n' "${diff_base_attempts[@]}" >&2
}

diff_base_path_changed() {
  [[ -n "$diff_base" && -n "$(git diff --name-only "$diff_base" "${CI_COMMIT_SHA:-HEAD}" -- "$@")" ]]
}



server_listen_address() {
  local log="$1" pattern="${2:-listening on }"
  sed -n "s/.*${pattern}\\([^ ]*\\).*/\\1/p" "$log" 2>/dev/null | head -n 1
}

server_process_alive() {
  local pid="$1" state stat
  [[ -n "$pid" ]] || return 1
  kill -0 "$pid" 2>/dev/null || return 1
  if [[ -r "/proc/$pid/stat" ]]; then
    IFS= read -r stat <"/proc/$pid/stat" || return 1
    state="${stat##*) }"
    state="${state%% *}"
    [[ -n "$state" && "$state" != Z* ]]
    return
  fi
  if command -v ps >/dev/null 2>&1; then
    state="$(ps -o stat= -p "$pid" 2>/dev/null | tr -d '[:space:]')"
    [[ -n "$state" && "$state" != Z* ]]
    return
  fi
  return 0
}

server_start_and_await() {
  local binary="$1" config="$2" log="$3" label="${4:-hyleon-server}" tail_lines="${5:-0}"
  local hint="${6:-}" timeout_ms="${7:-120000}" pid waited_ms=0 started_ms elapsed_ms status=1
  "$binary" --config "$config" >"$log" 2>&1 &
  pid=$!
  # shellcheck disable=SC2034
  SERVER_PID=$pid
  SERVER_ADDRESS=""
  started_ms="$(date +%s%3N)"
  while (( waited_ms < timeout_ms )); do
    if ! server_process_alive "$pid"; then
      break
    fi
    if grep -q "listening on" "$log" 2>/dev/null; then
      SERVER_ADDRESS="$(server_listen_address "$log")"
      [[ -z "$SERVER_ADDRESS" ]] || return 0
    fi
    sleep 0.1
    waited_ms=$((waited_ms + 100))
  done
  elapsed_ms=$(($(date +%s%3N) - started_ms))
  if ! server_process_alive "$pid"; then
    echo "${label} exited during startup after ${elapsed_ms}ms:" >&2
  else
    status=2
    echo "${label} did not report a listening address within ${timeout_ms}ms:" >&2
  fi
  if [[ -s "$log" ]]; then
    echo "--- ${log} ---" >&2
    if (( tail_lines > 0 )); then tail -n "$tail_lines" "$log" >&2; else cat "$log" >&2; fi
  else
    echo "${log} is empty: the server had not printed its first line" >&2
  fi
  if (( status == 2 )); then
    ps -o pid,stat,etime,time,command -p "$pid" >&2 || true
    [[ -z "$hint" ]] || echo "$hint" >&2
  fi
  return "$status"
}

server_stop() {
  local pid="$1" label="${2:-hyleon-server}" grace_ms="${3:-10000}" waited_ms=0
  [[ -n "$pid" ]] || return 0
  kill -TERM "$pid" 2>/dev/null || return 0
  while (( waited_ms < grace_ms )); do
    server_process_alive "$pid" || break
    sleep 0.1
    waited_ms=$((waited_ms + 100))
  done
  if server_process_alive "$pid"; then
    echo "${label} still running ${waited_ms}ms after SIGTERM; sending SIGKILL" >&2
    kill -KILL "$pid" 2>/dev/null || true
  fi
  wait "$pid" 2>/dev/null || true
}

server_write_config() {
  local target="$1" metadata_path="$2" auth_method="${3:-trust}" auth_password="${4:-}"
  local shutdown_timeout_ms="${5:-}"

  {
    printf '[server]\nhost = "127.0.0.1"\nport = 0\ndefault_catalog = "hyleon"\n'
    if [[ -n "$shutdown_timeout_ms" ]]; then
      printf 'shutdown_timeout_ms = %s\n' "$shutdown_timeout_ms"
    fi
    printf '\n[auth]\nmethod = "%s"\nbootstrap_role = "hyleon"\n' "$auth_method"
    if [[ -n "$auth_password" ]]; then
      local password_file="${target}.password"
      printf '%s' "$auth_password" >"$password_file"
      chmod 600 "$password_file"
      printf 'bootstrap_password_file = "%s"\n' "$password_file"
    fi
    printf '\n[metadata_store]\ntype = "duckdb"\npath = "%s"\n' "$metadata_path"
  } >"$target"
}

server_create_catalog() {
  local address="$1" name="$2" location="$3" read_only="${4:-false}" password="${5:-}"
  local host="${address%:*}" port="${address##*:}"
  local psql_bin="${PSQL:-psql}"
  if ! command -v "$psql_bin" >/dev/null 2>&1; then
    echo "server_create_catalog: psql is required to create catalog $name" >&2
    return 1
  fi
  local dsn="host=$host port=$port user=hyleon dbname=system connect_timeout=2"
  local statement="CREATE DATABASE IF NOT EXISTS $name LOCATION '$location' WITH (READ_ONLY = $read_only);"
  if [[ -n "$password" ]]; then
    PGPASSWORD="$password" "$psql_bin" "$dsn" -X -q -v ON_ERROR_STOP=1 -c "$statement"
  else
    "$psql_bin" "$dsn" -X -q -v ON_ERROR_STOP=1 -c "$statement"
  fi
}


hyleon_ctest_label_unit="unit"
hyleon_ctest_label_integration="integration"
hyleon_ctest_known_labels=(
  "$hyleon_ctest_label_unit"
  "$hyleon_ctest_label_integration"
)

hyleon_ctest_require_known_label() {
  local caller="$1" label="$2" known
  for known in "${hyleon_ctest_known_labels[@]}"; do
    [[ "$label" == "$known" ]] && return 0
  done
  echo "${caller}: ${label} is not a CTest label CMake registers; known labels: ${hyleon_ctest_known_labels[*]}" >&2
  return 2
}

ctest_hyleon() {
  local caller="${1:?ctest_hyleon needs a caller name}"
  shift
  local preset="" build_dir=""
  local -a include_labels=() exclude_labels=() pass_args=()
  while (($# > 0)); do
    case "$1" in
      --preset)
        (($# >= 2)) || { echo "${caller}: --preset needs a value" >&2; return 2; }
        preset="$2"; shift 2 ;;
      -d|--test-dir)
        (($# >= 2)) || { echo "${caller}: -d needs a value" >&2; return 2; }
        build_dir="$2"; shift 2 ;;
      --include)
        (($# >= 2)) || { echo "${caller}: --include needs a label" >&2; return 2; }
        include_labels+=("$2"); shift 2 ;;
      --exclude)
        (($# >= 2)) || { echo "${caller}: --exclude needs a label" >&2; return 2; }
        exclude_labels+=("$2"); shift 2 ;;
      --extra-ctest-arg)
        (($# >= 2)) || { echo "${caller}: --extra-ctest-arg needs a value" >&2; return 2; }
        pass_args+=("$2"); shift 2 ;;
      *)
        echo "${caller}: unexpected ctest_hyleon argument: $1" >&2; return 2 ;;
    esac
  done

  local -a where_args=() label_args=()
  if [[ -n "$preset" && -n "$build_dir" ]]; then
    echo "${caller}: ctest_hyleon takes either --preset or -d, not both" >&2
    return 2
  fi
  if [[ -n "$preset" ]]; then
    where_args=(--preset "$preset")
  elif [[ -n "$build_dir" ]]; then
    where_args=(--test-dir "$build_dir")
  else
    echo "${caller}: ctest_hyleon needs --preset or -d" >&2
    return 2
  fi

  local label joined_exclude
  for label in "${include_labels[@]}"; do
    hyleon_ctest_require_known_label "$caller" "$label" || return 2
    label_args+=(-L "$label")
  done
  for label in "${exclude_labels[@]}"; do
    hyleon_ctest_require_known_label "$caller" "$label" || return 2
  done
  if ((${#exclude_labels[@]} > 0)); then
    joined_exclude="$(IFS='|'; echo "${exclude_labels[*]}")"
    label_args+=(-LE "$joined_exclude")
  fi

  local selector listing total listing_status
  selector="${label_args[*]:-}"

  if ! listing="$(ctest "${where_args[@]}" -N ${label_args[@]+"${label_args[@]}"} 2>&1)"; then
    listing_status=$?
    echo "${caller}: ctest -N (${selector:-<no label filter>}) could not enumerate the test set (exit ${listing_status})" >&2
    printf '%s\n' "$listing" >&2
    return 2
  fi
  total="$(printf '%s\n' "$listing" | sed -n 's/^Total Tests: \([0-9][0-9]*\).*$/\1/p' | tail -n 1)"
  if [[ -z "$total" ]]; then
    echo "${caller}: ctest -N printed no 'Total Tests:' line for (${selector:-<no label filter>}); the gate cannot judge" >&2
    printf '%s\n' "$listing" >&2
    return 2
  fi
  if ((total == 0)); then
    echo "${caller}: the label filter (${selector:-<none>}) selects 0 tests; the gate cannot judge" >&2
    return 2
  fi

  echo "${caller}: ctest ${where_args[*]} ${selector:-<no label filter>} selects ${total} test(s)"
  ctest "${where_args[@]}" ${label_args[@]+"${label_args[@]}"} ${pass_args[@]+"${pass_args[@]}"}
  return $?
}

failures=0

report() {
  if [ "$2" = "1" ]; then
    echo "ok   - $1"
  else
    echo "FAIL - $1" >&2
    failures=$((failures + 1))
  fi
}

expect_failure() {
  if [ "${1:-0}" = "0" ]; then printf '1'; else printf '0'; fi
}

report_count() {
  sed 's/0$/0/;s/[1-9][0-9]*/1/'
}

require_tool() {
  local context="$1"
  shift
  local missing=() name
  for name in "$@"; do
    if ! command -v "$name" >/dev/null 2>&1; then
      missing+=("$name")
    fi
  done
  if ((${#missing[@]} > 0)); then
    echo "$context: ${missing[*]} is required but not on PATH; install it instead of reading this as a pass" >&2
    return 2
  fi
}
