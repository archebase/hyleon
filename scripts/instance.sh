#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

env_recorded() {
  local file="$1"
  local key="$2"
  if [[ ! -f "$file" ]]; then
    return 0
  fi
  sed -n "s|^${key}=||p" "$file" | tail -n 1
}

env_set() {
  local file="$1"
  shift
  if (($# == 0)); then
    return 0
  fi
  local pair
  local -a patterns=()
  for pair in "$@"; do
    patterns+=(-e "^${pair%%=*}=")
  done
  if [[ ! -f "$file" ]]; then
    printf '# Written by scripts/instance.sh; one KEY=VALUE per line.
' >"$file"
  fi
  local staging
  staging="$(mktemp "${file}.XXXXXX")"
  grep -v "${patterns[@]}" "$file" >"$staging" || true
  printf '%s
' "$@" >>"$staging"
  mv -- "$staging" "$file"
}

env_resolve() {
  local fallback="$1"
  local key="$2"
  local current="${!key-}"
  if [[ -n "$current" ]]; then
    printf '%s' "$current"
  else
    printf '%s' "$fallback"
  fi
}

default_jobs() {
  local cpus
  cpus="$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || echo 1)"
  if [[ ! "$cpus" =~ ^[0-9]+$ ]] || ((10#$cpus < 1)); then
    cpus=1
  fi
  if ((10#$cpus > 32)); then
    cpus=32
  fi
  printf '%s' "$((10#$cpus))"
}

setup_local_env() {
  local root="$repo_root" file="$repo_root/.agent.env"
  export HYLEON_AGENT_ENV_FILE="$file"
  if [[ -z "${HOME:-}" ]]; then
    echo "instance.sh: HOME is not set; cannot locate cache directories under \$HOME/.cache/hyleon" >&2
    return 1
  fi
  local scratch jobs
  scratch="$(env_resolve "$root/.agent-tmp" TMPDIR)"
  jobs="$(default_jobs)"
  local -a pairs=(
    "TMPDIR=$scratch"
    "HYLEON_PG_REGRESS_OUTPUT_DIR=$(env_resolve "$scratch/pg-regress/out" HYLEON_PG_REGRESS_OUTPUT_DIR)"
    "HYLEON_METADATA_TEST_SCRATCH_DIR=$(env_resolve "$scratch/metadata-scratch" HYLEON_METADATA_TEST_SCRATCH_DIR)"
    "SCCACHE_DIR=$(env_resolve "$HOME/.cache/hyleon/sccache" SCCACHE_DIR)"
    "VCPKG_DEFAULT_BINARY_CACHE=$(env_resolve "$HOME/.cache/hyleon/vcpkg-binary" VCPKG_DEFAULT_BINARY_CACHE)"
    "CMAKE_BUILD_PARALLEL_LEVEL=$(env_resolve "$jobs" CMAKE_BUILD_PARALLEL_LEVEL)"
    "CTEST_PARALLEL_LEVEL=$(env_resolve "$jobs" CTEST_PARALLEL_LEVEL)"
  )
  export "${pairs[@]}"
  mkdir -p     "$TMPDIR"     "$HYLEON_PG_REGRESS_OUTPUT_DIR"     "$HYLEON_METADATA_TEST_SCRATCH_DIR"     "$SCCACHE_DIR"     "$VCPKG_DEFAULT_BINARY_CACHE"
  env_set "$file" "${pairs[@]}"
}

setup_local_env

state_dir="$TMPDIR"
pid_file="$state_dir/hyleon-instance.pid"
log_file="$state_dir/hyleon-instance.log"
config_file="$state_dir/hyleon-instance.toml"

usage() {
  cat <<'USAGE'
Usage: scripts/instance.sh <command> [options]
  start [--config FILE] [--binary PATH]  Start an instance from the deployment template and write its listen address to .agent.env
  stop                                   Stop the instance (SIGTERM, then SIGKILL after 10 seconds)
  status                                 Print the process and listen address
  logs                                   Follow the server log
  psql [psql arguments...]               Open psql against the resolved address
Options:
  --config FILE   Deployment template (default: integration_test/regress/deployments/rw.toml)
  --binary PATH   Server binary (default: build/release/src/hyleon_server/hyleon-server)
USAGE
}

command_name="${1:-}"
if [[ -z "$command_name" ]]; then
  usage >&2
  exit 2
fi
shift

config_template="$repo_root/integration_test/regress/deployments/rw.toml"
binary="$repo_root/build/release/src/hyleon_server/hyleon-server"
passthrough=()

while (($# > 0)); do
  case "$1" in
    --config)
      config_template="${2:?--config requires a deployment template path}"
      shift 2
      ;;
    --config=*)
      config_template="${1#*=}"
      shift
      ;;
    --binary)
      binary="${2:?--binary requires a hyleon-server path}"
      shift 2
      ;;
    --binary=*)
      binary="${1#*=}"
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    --*)
      echo "instance.sh: unknown option $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      passthrough+=("$1")
      shift
      ;;
  esac
done

running_pid() {
  local pid=''
  if [[ -f "$pid_file" ]]; then
    pid="$(head -n 1 "$pid_file" || true)"
  fi
  if server_process_alive "$pid"; then
    printf '%s' "$pid"
    return 0
  fi
  rm -f "$pid_file"
  return 0
}

recorded_address() {
  env_recorded "$HYLEON_AGENT_ENV_FILE" HYLEON_SERVER_ADDR
}

address_from_log() {
  if [[ ! -f "$log_file" ]]; then
    return 0
  fi
  server_listen_address "$log_file" || true
}

port_open() {
  local host="$1"
  local port="$2"
  if command -v ss >/dev/null 2>&1; then
    ss -ltnH "sport = :$port" 2>/dev/null | grep -q .
    return $?
  fi
  if command -v timeout >/dev/null 2>&1; then
    timeout 2 bash -c 'exec 3<>"/dev/tcp/$1/$2"' _ "$host" "$port" 2>/dev/null
    return $?
  fi
  (exec 3<>"/dev/tcp/$host/$port") 2>/dev/null
}

report_status() {
  local pid="$1"
  local address host port
  echo "hyleon-server is running (pid $pid)"
  echo "  Log: $log_file"
  address="$(recorded_address || true)"
  if [[ -z "$address" ]]; then
    address="$(address_from_log)"
  fi
  if [[ -z "$address" ]]; then
    echo "  Listen address: unknown (not found in .agent.env or the log)"
    return 0
  fi
  host="${address%:*}"
  port="${address##*:}"
  if port_open "$host" "$port"; then
    echo "  Listen address: $address (reachable)"
  else
    echo "  Listen address: $address (unreachable; the process may still be starting or stuck)"
  fi
  return 0
}

start_instance() {
  local pid
  pid="$(running_pid)"
  if [[ -n "$pid" ]]; then
    echo "hyleon-server is already running (pid $pid); no changes made"
    report_status "$pid"
    return 0
  fi

  if [[ ! -x "$binary" ]]; then
    echo "instance.sh: executable hyleon-server not found: $binary" >&2
    echo "Build the release tree first (cmake --preset release && cmake --build build/release), or pass --binary" >&2
    return 1
  fi
  if [[ ! -f "$config_template" ]]; then
    echo "instance.sh: deployment template not found: $config_template (pass --config)" >&2
    return 1
  fi

  mkdir -p "$state_dir/lake" "$state_dir/lake-ro" "$state_dir/library"
  sed -e "s|@LAKE@|$state_dir/lake|g" \
    -e "s|@LAKE_RO@|$state_dir/lake-ro|g" \
    -e "s|@METADATA@|$state_dir/metadata.duckdb|g" \
    -e "s|@LIBRARY_DIR@|$state_dir/library|g" \
    "$config_template" >"$config_file"

  : >"$log_file"
  server_start_and_await "$binary" "$config_file" "$log_file" hyleon-server 20 \
    "See logs: scripts/instance.sh logs; clean up: scripts/instance.sh stop" || {
    local status=$?
    if (( status == 1 )); then
      wait "$SERVER_PID" 2>/dev/null || true
      rm -f "$pid_file"
    fi
    return 1
  }
  local address="$SERVER_ADDRESS"
  pid="$SERVER_PID"
  printf '%s\n' "$pid" >"$pid_file"
  echo "hyleon-server started (pid $pid); waiting for the listen address in the log..."

  if command -v "${PSQL:-psql}" >/dev/null 2>&1; then
    server_create_catalog "$address" hyleon "$state_dir/lake" false ||
      echo "instance.sh: could not create the hyleon catalog" >&2
    server_create_catalog "$address" hyleon_ro "$state_dir/lake-ro" true ||
      echo "instance.sh: could not create the hyleon_ro catalog" >&2
  else
    echo "instance.sh: psql not found; skipping example catalog creation" >&2
  fi

  local host="${address%:*}"
  local port="${address##*:}"
  env_set "$HYLEON_AGENT_ENV_FILE" "HYLEON_SERVER_ADDR=$address" "HYLEON_SERVER_PORT=$port"

  echo "hyleon-server is listening on $address (pid $pid)"
  echo "  Log: $log_file"
  echo "  Deployment: $config_file"
  echo "  Address written to $HYLEON_AGENT_ENV_FILE; run 'source .agent.env' in the current shell to export HYLEON_SERVER_ADDR"
  return 0
}

stop_instance() {
  local pid
  pid="$(running_pid)"
  if [[ -z "$pid" ]]; then
    echo "hyleon-server is not running"
    return 0
  fi

  server_stop "$pid"
  rm -f "$pid_file"
  echo "hyleon-server stopped (pid $pid)"
  return 0
}

instance_status() {
  local pid
  pid="$(running_pid)"
  if [[ -z "$pid" ]]; then
    echo "hyleon-server is not running"
    return 0
  fi
  report_status "$pid"
}

show_logs() {
  if [[ ! -f "$log_file" ]]; then
    echo "instance.sh: no log yet: $log_file; run scripts/instance.sh start first" >&2
    return 1
  fi
  echo "Log: $log_file" >&2
  tail -n 50 "$log_file"
}

open_psql() {
  local pid address host port
  pid="$(running_pid)"
  if [[ -z "$pid" ]]; then
    echo "instance.sh: hyleon-server is not running; run scripts/instance.sh start first" >&2
    return 1
  fi
  address="$(recorded_address || true)"
  if [[ -z "$address" ]]; then
    echo "instance.sh: $HYLEON_AGENT_ENV_FILE has no HYLEON_SERVER_ADDR; run start again" >&2
    return 1
  fi
  if ! command -v psql >/dev/null 2>&1; then
    echo "instance.sh: psql not found; install the PostgreSQL 16 client" >&2
    return 1
  fi
  host="${address%:*}"
  port="${address##*:}"
  echo "psql -h $host -p $port -U hyleon -d hyleon" >&2
  exec psql -h "$host" -p "$port" -U hyleon -d hyleon "${passthrough[@]+"${passthrough[@]}"}"
}

case "$command_name" in
  start) start_instance ;;
  stop) stop_instance ;;
  status) instance_status ;;
  logs) show_logs ;;
  psql) open_psql ;;
  -h | --help) usage ;;
  *)
    echo "instance.sh: unknown subcommand $command_name" >&2
    usage >&2
    exit 2
    ;;
esac
