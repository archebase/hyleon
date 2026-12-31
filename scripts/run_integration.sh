#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

usage() {
  cat <<'EOF'
usage: run_integration.sh <pg_regress|pgwire|udf_library|sql_surface|server_cli> <hyleon-server binary> [suite-specific args...]
  pg_regress  <hyleon-server binary>
  pgwire      <hyleon-server binary>
  udf_library <hyleon-server binary> [work dir]
  sql_surface <hyleon-server binary> [work dir]
  server_cli  <hyleon-server binary> [work dir]
EOF
}

pg_regress_data_root=/tmp/hyleon-pg-regress
pg_regress_lock=/tmp/hyleon-pg-regress.lock
pg_regress_lock_timeout_s=1800

join_process_group() {
  local target="${1:-}"
  if [[ -z "$target" ]] || ! [[ "$target" =~ ^[0-9]+$ ]] || ((target <= 1)); then
    return 1
  fi
  if [[ "$(ps -o pgid= -p "$target" 2>/dev/null | tr -d ' ')" != "$target" ]]; then
    echo "pg_regress: HYLEON_PG_REGRESS_LOCK_GROUP=$target is not a process group leader; taking the data root lock directly" >&2
    return 1
  fi
  python3 -c 'import os, sys; os.setpgid(0, int(sys.argv[1]))' "$target"
}

hold_data_root_lock() {
  join_process_group "${HYLEON_PG_REGRESS_LOCK_GROUP:-}" && return 0
  exec 9>"$pg_regress_lock"
  flock -w "$pg_regress_lock_timeout_s" 9
}

normalize_journey_paths() {
  local work="$1"
  local repo="$2"
  local run_dir
  local resolved_etc
  run_dir="$(cd "$work" && pwd -P)"
  resolved_etc="$(cd /etc && pwd -P)"
  local expression=()
  # Replace the resolved path first: on macOS the physical path has a /private prefix, and replacing
  # the shorter logical path first would leave that prefix behind.
  if [[ "$run_dir" != "$work" ]]; then
    expression+=(-e "s#$run_dir#<work>#g")
  fi
  expression+=(-e "s#$work#<work>#g")
  expression+=(-e "s#$repo#<repo>#g")
  if [[ "$resolved_etc" != "/etc" ]]; then
    expression+=(-e "s#$resolved_etc/hyleon_outside.duckdb_extension#/etc/hyleon_outside.duckdb_extension#g")
  fi
  sed "${expression[@]}"
}

run_pg_regress() {
  if (( $# > 1 )); then
    usage >&2
    exit 2
  fi
  binary="$1"
  regress_dir="$repo_root/integration_test/regress"

  pg_regress="${HYLEON_PG_REGRESS:-$(command -v pg_regress || true)}"
  if [[ -z "$pg_regress" || ! -x "$pg_regress" ]]; then
    echo "run_integration.sh needs pg_regress (install PostgreSQL 16 test tools)" >&2
    exit 1
  fi

  work_dir="$(mktemp -d)"
  output_dir="${HYLEON_PG_REGRESS_OUTPUT_DIR:-$work_dir/out}"

  cleanup() {
    server_stop "${SERVER_PID:-}"
    if [[ -n "${keep_work_dir:-}" ]]; then
      echo "pg_regress results kept in $work_dir" >&2
    else
      rm -rf "$work_dir"
    fi
  }
  trap cleanup EXIT

  hold_data_root_lock || {
    echo "pg_regress: $pg_regress_lock is held by another run for more than ${pg_regress_lock_timeout_s}s" >&2
    exit 1
  }
  mkdir -p "$pg_regress_data_root"
  data_dir="$pg_regress_data_root"

  rm -rf "$pg_regress_data_root"
  mkdir -p "$data_dir/lake" "$data_dir/lake-ro" "$data_dir/copy" "$output_dir" \
    "$data_dir/scratch" "$data_dir/lance/test/.tmp" "$data_dir/video/test"
  cp -R "$repo_root/src/physical_ai/lance/test/data" "$data_dir/lance/test/data"
  cp -R "$repo_root/src/physical_ai/video/test/data" "$data_dir/video/test/data"
  for suite in "$regress_dir"/sql/*.sql; do
    mkdir -p "$data_dir/scratch/$(basename "$suite" .sql)/tmp"
  done
  printf 'id,note\n1,first\n2,second\n' >"$data_dir/copy/rows.csv"
  "$repo_root/integration_test/library/build_library.sh" "$data_dir/library" > /dev/null

  cp -R "$repo_root/src/physical_ai/lance/test/data/test_data.lance" "$data_dir/lake-ro/items.lance"

  launcher="$work_dir/pg_regress_psql.sh"
  cat >"$launcher" <<'LAUNCHER'
#!/usr/bin/env bash
set -euo pipefail

unset PGOPTIONS PGDATESTYLE PGTZ PGCLIENTENCODING
export LC_ALL=C LANG=C

exec "$@"
LAUNCHER
  chmod +x "$launcher"

  config="$work_dir/hyleon.toml"
  sed -e "s|@LAKE@|$data_dir/lake|g" \
    -e "s|@LAKE_RO@|$data_dir/lake-ro|g" \
    -e "s|@METADATA@|$data_dir/metadata.duckdb|g" \
    -e "s|@LIBRARY_DIR@|$data_dir/library|g" \
    "$regress_dir/deployments/rw.toml" >"$config"

  server_start_and_await "$binary" "$config" "$work_dir/server.log" || exit 1
  address="$SERVER_ADDRESS"
  host="${address%:*}"
  port="${address##*:}"
  server_create_catalog "$address" hyleon "$data_dir/lake" false || exit 1
  server_create_catalog "$address" hyleon_ro "$data_dir/lake-ro" true || exit 1

  expected_dir="$regress_dir"
  if [[ "$(uname -s)" == "Darwin" && -d "$regress_dir/expected-darwin/expected" ]]; then
    # The Darwin transcripts assume standard macOS /private/tmp and /private/etc resolution.
    local resolved_tmp resolved_etc
    resolved_tmp="$(cd /tmp && pwd -P)"
    resolved_etc="$(cd /etc && pwd -P)"
    if [[ "$resolved_tmp" == "/private/tmp" && "$resolved_etc" == "/private/etc" ]]; then
      expected_dir="$regress_dir/expected-darwin"
    fi
  fi

  status=0
  "$pg_regress" \
    --use-existing \
    --host "$host" \
    --port "$port" \
    --user hyleon \
    --dbname hyleon \
    --inputdir "$regress_dir" \
    --expecteddir "$expected_dir" \
    --outputdir "$output_dir" \
    --schedule "$regress_dir/schedule" \
    --launcher "$launcher" \
    --max-concurrent-tests 8 || status=$?

  if ((status != 0)); then
    echo "pg_regress failed; the diff is what changed:" >&2
    if [[ -f "$output_dir/regression.diffs" ]]; then
      cat "$output_dir/regression.diffs" >&2
    fi
    keep_work_dir=1
  fi
  exit "$status"
}

run_pgwire() {
  if (( $# > 1 )); then
    usage >&2
    exit 2
  fi
  binary="$1"
  test_dir="$repo_root/integration_test"
  driver_dir="$test_dir/driver"

  if ! command -v uv >/dev/null 2>&1; then
    echo "run_integration.sh needs uv (install uv and retry)" >&2
    exit 1
  fi

  work_dir="$(mktemp -d)"
  mkdir -p "$work_dir/lake" "$work_dir/lake-scram"

  pids=()
  labels=()

  shutdown_timeout_ms=5000
  stop_grace_ms=$((shutdown_timeout_ms * 2))

  cleanup() {
    local index
    for ((index = 0; index < ${#pids[@]}; index++)); do
      server_stop "${pids[index]}" "hyleon-server (${labels[index]})" "$stop_grace_ms"
    done
    rm -rf "$work_dir"
  }
  trap cleanup EXIT

  STARTED_ADDRESS=''
  launch_instance() {
    local name="$1" method="$2" password="$3" lake="$4"
    local config="$work_dir/$name.toml"
    local log="$work_dir/$name.log"
    server_write_config "$config" "$work_dir/metadata-$name.duckdb" "$method" "$password" \
      "$shutdown_timeout_ms"
    cat >>"$config" <<TOML

[session]
timezone = "UTC"
TOML
    server_start_and_await "$binary" "$config" "$log" "hyleon-server ($name)" || exit 1
    server_create_catalog "$SERVER_ADDRESS" hyleon "$lake" false "$password" || exit 1
    pids+=("$SERVER_PID")
    labels+=("$name")
    STARTED_ADDRESS="$SERVER_ADDRESS"
  }

  launch_instance trusted trust '' "$work_dir/lake"
  trusted_address="$STARTED_ADDRESS"
  launch_instance scram scram-sha-256 'hyleon-scram-secret' "$work_dir/lake-scram"
  scram_address="$STARTED_ADDRESS"

  echo "driver tests against ${trusted_address} and ${scram_address}"
  (
    cd "$driver_dir"
    HYLEON_PGWIRE_ADDR="$trusted_address" HYLEON_PGWIRE_USER=hyleon HYLEON_PGWIRE_DATABASE=hyleon \
      HYLEON_PGWIRE_SCRAM_ADDR="$scram_address" HYLEON_PGWIRE_SCRAM_USER=hyleon \
      HYLEON_PGWIRE_SCRAM_PASSWORD=hyleon-scram-secret \
      uv run --frozen pytest
  )
}

run_udf_library() {
  if (( $# > 2 )); then
    usage >&2
    exit 2
  fi
  binary="$1"
  server="$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")"
  work="${2:-$(mktemp -d)}"
  repo="$repo_root"
  psql_bin="${PSQL:-psql}"
  mkdir -p "$work"

  library_dir="$work/libraries"
  "$repo/integration_test/library/build_library.sh" "$library_dir" > /dev/null
  replacement_dir="$work/replacement"
  "$repo/integration_test/library/build_library.sh" "$replacement_dir" "" 2000 > /dev/null
  third_dir="$work/third"
  "$repo/integration_test/library/build_library.sh" "$third_dir" "" 3000 > /dev/null

  server_write_config "$work/hyleon.toml" "$work/metadata.duckdb"
  cat >>"$work/hyleon.toml" <<TOML

[engine]
dynamic_library_path = "$library_dir"
require_library_signature = false
TOML
  mkdir -p "$work/lake"

  start_server() {
    current_phase="$1"
    server_start_and_await "$server" "$work/hyleon.toml" "$work/server-$1.log" "the server" || exit 1
    port="${SERVER_ADDRESS##*:}"
    server_create_catalog "$SERVER_ADDRESS" hyleon "$work/lake" false || exit 1
  }

  stop_server() {
    local status=0
    kill -TERM "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || status=$?
    if [[ $status -ne 0 ]]; then
      echo "server: exited with $status on shutdown" >> "$output"
      tail -5 "$work/server-$current_phase.log" 2>/dev/null | sed 's/^/server: /' >> "$output" || true
    fi
  }

  output="$work/journey.out"
  : > "$output"

  on_exit() {
    local status=$?
    if [[ $status -ne 0 ]]; then
      if [[ -s "$output" ]]; then
        echo "--- journey output ---" >&2
        cat "$output" >&2
      fi
      if [[ -n "${current_phase:-}" && -f "$work/server-$current_phase.log" ]]; then
        echo "--- server-$current_phase.log ---" >&2
        tail -40 "$work/server-$current_phase.log" >&2 || true
      fi
    fi
  }
  trap on_exit EXIT

  step() {
    local phase="$1"
    start_server "$phase"
    sed -n 's/.*\(functions=[0-9]* functions_disabled=[0-9]* functions_changed=[0-9]* functions_skipped=[0-9]*\).*/server: \1/p' \
      "$work/server-$phase.log" | head -1 >> "$output"
    "$psql_bin" "host=127.0.0.1 port=$port user=hyleon dbname=hyleon" -X -A -t \
      -f "$repo/integration_test/library/sql/$phase.sql" >> "$output" 2>&1
    stop_server
  }

  step phase1_create

  step phase2_after_restart

  cp "$replacement_dir"/hyleon_test_udf.* "$library_dir"/
  step phase3_replaced

  rm -f "$library_dir"/hyleon_test_udf.duckdb_extension
  step phase5_missing

  cp "$replacement_dir"/hyleon_test_udf.* "$library_dir"/
  step phase6_restored

  start_server phase7_new_build
  sed -n 's/.*\(functions=[0-9]* functions_disabled=[0-9]* functions_changed=[0-9]* functions_skipped=[0-9]*\).*/server: \1/p' \
    "$work/server-phase7_new_build.log" | head -1 >> "$output"
  mv "$third_dir"/hyleon_test_udf.duckdb_extension "$library_dir"/
  "$psql_bin" "host=127.0.0.1 port=$port user=hyleon dbname=hyleon" -X -A -t \
    -f "$repo/integration_test/library/sql/phase7_new_build.sql" >> "$output" 2>&1
  stop_server

  step phase8_declarations

  normalized="$work/journey.normalized.out"
  normalize_journey_paths "$work" "$repo" < "$output" > "$normalized"

  expected="$repo/integration_test/library/expected/udf_library.out"
  if ! diff -u "$expected" "$normalized"; then
    echo "the journey output changed: update $expected if the difference is intended" >&2
    exit 1
  fi
  echo "the shared library journey passed"
}

run_sql_surface() {
  if (( $# > 2 )); then
    usage >&2
    exit 2
  fi
  binary="$1"
  server="$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")"
  work="${2:-$(mktemp -d)}"
  repo="$repo_root"
  psql_bin="${PSQL:-psql}"
  mkdir -p "$work/lake" "$work/tmp"

  server_write_config "$work/hyleon.toml" "$work/metadata.duckdb"
  cat >>"$work/hyleon.toml" <<TOML

[engine]
temp_directory = "$work/tmp"
TOML
  server_start_and_await "$server" "$work/hyleon.toml" "$work/server.log" "the server" || exit 1
  trap 'server_stop "$SERVER_PID" "the server"' EXIT
  port="${SERVER_ADDRESS##*:}"
  server_create_catalog "$SERVER_ADDRESS" hyleon "$work/lake" false || exit 1
  connection="host=127.0.0.1 port=$port user=hyleon dbname=hyleon"

  sql() { "$psql_bin" -X -A -t -q "$connection" -c "$1" 2>&1 || true; }

  sql "CREATE TABLE nulls (id BIGINT, label VARCHAR NOT NULL);" > /dev/null
  "$psql_bin" -X -q "$connection" -c '\d nulls' > "$work/describe.txt" 2>&1
  report "a NOT NULL declaration is reported by the catalog" \
    "$(grep -c 'not null' "$work/describe.txt" | report_count)"
  report "an INSERT of NULL is refused" \
    "$(sql "INSERT INTO nulls VALUES (1, NULL);" | grep -c 'marked non-null' | report_count)"
  sql "INSERT INTO nulls VALUES (2, 'kept');" > /dev/null
  report "a valid row is accepted" \
    "$(sql "SELECT count(*) FROM nulls;" | grep -c '^1$' | report_count)"

  notice="$(sql "CREATE TABLE keyed (id BIGINT PRIMARY KEY, label VARCHAR);")"
  report "a primary key warns that it is not enforced" \
    "$(printf '%s' "$notice" | grep -c 'not enforced' | report_count)"

  sql "CREATE TABLE upserts (k VARCHAR, v BIGINT);" > /dev/null
  sql "INSERT INTO upserts VALUES ('a', 1), ('b', 2);" > /dev/null
  sql "INSERT INTO upserts VALUES ('b', 20), ('c', 3) ON CONFLICT (k) DO UPDATE SET v = EXCLUDED.v;" > /dev/null
  sql "INSERT INTO upserts VALUES ('c', 999) ON CONFLICT (k) DO NOTHING;" > /dev/null
  report "an upsert without a column list updates and inserts" \
    "$(sql "SELECT k || '=' || v FROM upserts ORDER BY k;" | tr '\n' ' ' | grep -c 'a=1 b=20 c=3' | report_count)"
  report "ON CONFLICT without the key names what it needs" \
    "$(sql "INSERT INTO upserts VALUES ('d', 4) ON CONFLICT DO NOTHING;" | grep -c 'conflict columns' | report_count)"

  frame="$repo/src/physical_ai/video/test/data/frames.h264"
  report "an Annex-B frame decodes to a JPEG" \
    "$(sql "SELECT starts_with(hex(decode_h264_frame((SELECT content FROM read_blob('$frame')), 0)), 'FFD8FF')::INTEGER;" |
      grep -c '^1$' | report_count)"
  report "several Annex-B frames decode in one call" \
    "$(sql "SELECT list_count(decode_h264_frames((SELECT content FROM read_blob('$frame')), [0, 1]));" |
      grep -c '^2$' | report_count)"

  report "length of a BLOB counts bytes" \
    "$(sql "SELECT length('\x68\xC3\xA9llo'::BLOB), octet_length('\x68\xC3\xA9llo'::BLOB), size('\x68\xC3\xA9llo'::BLOB);" |
      grep -c '^6|6|6$' | report_count)"
  report "a BLOB length over a column leaves the character count of text alone" \
    "$(sql "SELECT length(v), length(t) FROM (VALUES ('\x68\xC3\xA9llo'::BLOB, 'héllo')) AS r(v, t);" |
      grep -c '^6|5$' | report_count)"
  report "a NULL BLOB has a NULL length" \
    "$(sql "SELECT length(NULL::BLOB) IS NULL AND size(NULL::BLOB) IS NULL;" | grep -c '^t$' | report_count)"

  explain="$(sql "SET ai_model='surface-model'; EXPLAIN SELECT label, ai_eval('tag {0}', label) FROM (VALUES ('a')) AS t(label);")"
  report "the plan names the model and the prompt column" \
    "$(printf '%s' "$explain" | grep -c 'ai_calls=ai_eval prompt_column=label' | report_count)"
  report "the plan names the model setting" \
    "$(printf '%s' "$explain" | grep -c 'ai_model=surface-model' | report_count)"

  refusal="$("$psql_bin" -X -q "host=127.0.0.1 port=$port user=hyleon dbname=not_a_catalog" -c 'SELECT 1;' 2>&1 || true)"
  report "a missing database lists the ones that exist" \
    "$(printf '%s' "$refusal" | grep -c 'available databases: hyleon' | report_count)"

  if [ "$failures" -ne 0 ]; then
    echo "$failures assertion(s) failed; the server log follows" >&2
    cat "$work/server.log" >&2
    exit 1
  fi
  echo "the SQL surface behaves as the declarations say"
}

run_server_cli() {
  if (( $# > 2 )); then
    usage >&2
    exit 2
  fi
  binary="$1"
  server="$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")"
  work="${2:-$(mktemp -d)}"
  mkdir -p "$work"

  last_status=0
  last_output=""
  run() {
    last_status=0
    last_output="$("$@" 2>&1)" || last_status=$?
  }

  printed() {
    case "$last_output" in
      *"$1"*) expect_failure 0 ;;
      *) expect_failure 1 ;;
    esac
  }

  run "$server" --version
  report "--version succeeds" "$(expect_failure "$last_status")"
  report "--version names the binary and its version" "$(printed 'hyleon-server ')"
  report "--version does not open the query engine" "$(expect_failure "$([ "$(printf '%s' "$last_output" | wc -l)" -le 1 ] && printf 0 || printf 1)")"

  run "$server" --help
  report "--help succeeds" "$(expect_failure "$last_status")"
  report "--help prints the usage" "$(printed 'usage: ')"
  report "--help documents every flag" "$(printed --print-config)"

  run "$server" -h
  report "-h is the same request as --help" "$(expect_failure "$last_status")"

  run "$server" --not-a-flag
  report "an unknown argument is refused" "$(expect_failure "$((last_status - 2))")"
  report "the refusal names the argument" "$(printed 'unknown argument: --not-a-flag')"
  report "the refusal prints the usage" "$(printed 'usage: ')"

  run "$server" --config "$work/missing.toml"
  report "a missing configuration file is refused" "$(expect_failure "$((last_status - 2))")"
  report "the refusal names the file" "$(printed 'missing.toml')"

  printf 'this is not toml\n' >"$work/broken.toml"
  run "$server" --config "$work/broken.toml"
  report "a configuration file that does not parse is refused" "$(expect_failure "$((last_status - 2))")"
  report "the refusal names the file" "$(printed 'broken.toml')"

  server_write_config "$work/print.toml" "$work/print.duckdb"
  run "$server" --config "$work/print.toml" --print-config
  report "--print-config succeeds" "$(expect_failure "$last_status")"
  report "--print-config renders the server table" "$(printed '[server]')"
  report "--print-config renders the effective configuration" "$(printed "default_catalog = 'hyleon'")"
  report "--print-config renders the metadata backend" "$(printed "type = 'duckdb'")"

  server_write_config "$work/environment.toml" "$work/environment-metadata.duckdb"
  mkdir -p "$work/ignored"
  origin="$PWD"
  cd "$work/ignored"
  HYLEON_SERVER_CONFIG="$work/environment.toml" run "$server" --print-config
  cd "$origin"
  report "HYLEON_SERVER_CONFIG does not select the configuration file" "$(expect_failure "$((last_status - 2))")"
  report "the ignored environment falls back to hyleon.toml" "$(printed 'hyleon.toml')"

  mkdir -p "$work/default"
  server_write_config "$work/default/hyleon.toml" "$work/default/default-metadata.duckdb"
  origin="$PWD"
  cd "$work/default"
  run "$server" --print-config
  cd "$origin"
  report "hyleon.toml in the working directory is the default file" "$(expect_failure "$last_status")"
  report "the default file is the one that gets rendered" "$(printed 'default-metadata.duckdb')"

  if [ "$failures" -ne 0 ]; then
    echo "$failures CLI check(s) failed" >&2
    exit 1
  fi
  echo "all CLI checks passed"
}

subcommand="${1:-}"
case "$subcommand" in
  pg_regress | pgwire | udf_library | sql_surface | server_cli) ;;
  -h | --help | help)
    usage
    exit 0
    ;;
  "")
    usage >&2
    exit 2
    ;;
  *)
    echo "run_integration.sh: unknown command: $subcommand" >&2
    usage >&2
    exit 2
    ;;
esac
shift

if (( $# == 0 )) || [[ -z "${1:-}" ]]; then
  usage >&2
  exit 2
fi

case "$subcommand" in
  pg_regress) run_pg_regress "$@" ;;
  pgwire) run_pgwire "$@" ;;
  udf_library) run_udf_library "$@" ;;
  sql_surface) run_sql_surface "$@" ;;
  server_cli) run_server_cli "$@" ;;
esac
