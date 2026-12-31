#!/usr/bin/env bash
set -euo pipefail
# PostgreSQL on macOS aborts with "postmaster became multithreaded during startup" when the
# process locale is not fixed; the test database is always initialized with the C locale.
export LC_ALL=C
export LANG=C

usage='usage: postgres.sh start|stop|status|dsn'

state_dir="${RUNNER_TEMP:-${TMPDIR:-/tmp}}/hyleon-postgres"
state_file="$state_dir/state.env"
data_dir="$state_dir/data"
socket_dir="$state_dir/socket"

die() { echo "postgres.sh: $*" >&2; exit 1; }

find_pg_bin() {
  local candidate
  for candidate in /usr/lib/postgresql/16/bin; do
    if [[ -x "$candidate/initdb" && -x "$candidate/postgres" ]]; then
      printf '%s\n' "$candidate"
      return
    fi
  done
  if command -v pg_config >/dev/null 2>&1; then
    candidate="$(pg_config --bindir 2>/dev/null || true)"
    if [[ -n "$candidate" && -x "$candidate/initdb" && -x "$candidate/postgres" ]]; then
      printf '%s\n' "$candidate"
      return
    fi
  fi
  if command -v initdb >/dev/null 2>&1; then
    dirname "$(command -v initdb)"
    return
  fi
  die "PostgreSQL 16 server binaries are missing (need initdb and postgres)"
}

pg_bin=""

ensure_pg_bin() {
  if [[ -z "$pg_bin" ]]; then
    pg_bin="$(find_pg_bin)"
    export PATH="$pg_bin:$PATH"
  fi
}

run_as_root() {
  if [[ "$(id -u)" == "0" ]]; then
    local postgres_user
    postgres_user="$(getent passwd postgres | cut -d: -f1 || true)"
    [[ -n "$postgres_user" ]] || die "running as root but no postgres user exists"
    if command -v runuser >/dev/null 2>&1; then
      runuser -u "$postgres_user" -- "$@"
    else
      su -s /bin/sh "$postgres_user" -c "$(printf '%q ' "$@")"
    fi
  else
    "$@"
  fi
}

load_state() {
  [[ -f "$state_file" ]] || die "no running test PostgreSQL instance in $state_dir"
  # shellcheck source=/dev/null
  . "$state_file"
}

cleanup_stale() {
  if [[ -f "$state_file" ]]; then
    load_state
    if pg_isready -h 127.0.0.1 -p "$PORT" >/dev/null 2>&1; then
      die "test PostgreSQL is already running on port $PORT; run $0 stop first"
    fi
    rm -rf "$state_dir"
  fi
}

start() {
  ensure_pg_bin
  cleanup_stale
  mkdir -p "$state_dir"
  rm -rf "$data_dir" "$socket_dir"
  mkdir -p "$data_dir" "$socket_dir"
  local port
  port="$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)"
  local postgres_user=""
  if [[ "$(id -u)" == "0" ]]; then
    postgres_user="$(getent passwd postgres | cut -d: -f1 || true)"
    [[ -n "$postgres_user" ]] || die "running as root but no postgres user exists"
    chown -R "$postgres_user:$postgres_user" "$data_dir" "$socket_dir"
    chmod 0755 "$state_dir"
  fi
  trap 'rm -rf "$data_dir" "$socket_dir"' ERR
  run_as_root initdb -D "$data_dir" --auth-local=trust --auth-host=trust --username=postgres --encoding=UTF8 --no-locale >"$state_dir/initdb.log" 2>&1
  run_as_root pg_ctl -D "$data_dir" -l "$data_dir/postgres.log" -o "-h 127.0.0.1 -p $port -k $socket_dir" -w -t 60 start >/dev/null
  trap - ERR
  export PGHOST=127.0.0.1
  export PGPORT="$port"
  export PGUSER=postgres
  export PGDATABASE=postgres
  psql -v ON_ERROR_STOP=1 -c "CREATE ROLE hyleon LOGIN PASSWORD 'hyleon' SUPERUSER" >/dev/null
  createdb -O hyleon hyleon_metadata_test
  local run_as="0"
  if [[ "$(id -u)" == "0" ]]; then run_as="1"; fi
  cat >"$state_file" <<EOF
PG_BIN='$pg_bin'
PORT='$port'
DATA_DIR='$data_dir'
SOCKET_DIR='$socket_dir'
RUN_AS_ROOT='$run_as'
EOF
  chmod 0644 "$state_file"
  printf "export HYLEON_METADATA_TEST_DSN='host=127.0.0.1 port=%s dbname=hyleon_metadata_test user=hyleon password=hyleon'\n" "$port"
  printf 'test PostgreSQL 16 started on 127.0.0.1:%s\n' "$port" >&2
}

stop() {
  if [[ ! -f "$state_file" ]]; then
    rm -rf "$state_dir"
    return 0
  fi
  load_state
  export PATH="${PG_BIN:-$pg_bin}:$PATH"
  if pg_isready -h 127.0.0.1 -p "${PORT:-0}" >/dev/null 2>&1; then
    if [[ "${RUN_AS_ROOT:-0}" == "1" ]]; then
      run_as_root pg_ctl -D "$DATA_DIR" -m fast -w -t 60 stop >/dev/null 2>&1 || true
    else
      pg_ctl -D "$DATA_DIR" -m fast -w -t 60 stop >/dev/null 2>&1 || true
    fi
  fi
  rm -rf "$state_dir"
}

status() {
  if [[ ! -f "$state_file" ]]; then
    echo "not running"
    return 1
  fi
  load_state
  export PATH="${PG_BIN:-$pg_bin}:$PATH"
  if pg_isready -h 127.0.0.1 -p "$PORT" >/dev/null 2>&1; then
    echo "running on 127.0.0.1:$PORT"
    return 0
  fi
  echo "stopped"
  return 1
}

dsn() {
  load_state
  printf 'host=127.0.0.1 port=%s dbname=hyleon_metadata_test user=hyleon password=hyleon\n' "$PORT"
}

case "${1:-}" in
  start) start ;;
  stop) stop ;;
  status) status ;;
  dsn) dsn ;;
  -h|--help) printf '%s\n' "$usage" ;;
  *) printf '%s\n' "$usage" >&2; exit 2 ;;
esac
