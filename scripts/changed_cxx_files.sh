#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"
build_dir="$(hyleon_build_dir)"

usage() {
  echo "usage: $0 format|tidy [--full] [--list-inputs|--list-sources|--header-filter]" >&2
  exit 1
}

print_unique() {
  local -n shared="$1"
  shift
  local file candidate duplicate
  if ((${#shared[@]} > 0)); then
    printf '%s\n' "${shared[@]}"
  fi
  for file in "$@"; do
    duplicate=0
    for candidate in "${shared[@]}"; do
      if [[ "$file" == "$candidate" ]]; then
        duplicate=1
        break
      fi
    done
    if ((duplicate == 0)); then
      printf '%s\n' "$file"
    fi
  done
}

gate=""
list_inputs=0
list_sources_only=0
header_filter=0
full_analysis=0
for argument in "$@"; do
  case "$argument" in
    format | tidy) gate="$argument" ;;
    --list-inputs) list_inputs=1 ;;
    --list-sources) list_sources_only=1 ;;
    --header-filter) header_filter=1 ;;
    --full) full_analysis=1 ;;
    *) usage ;;
  esac
done
if [[ -z "$gate" ]]; then
  usage
fi
if ((list_inputs == 1 && list_sources_only == 1)); then
  usage
fi

head="${CI_COMMIT_SHA:-HEAD}"

if ((full_analysis == 0)); then
  if ! diff_base_resolve; then
    echo "No usable diff base; refusing to skip the repository-wide C++ scan. Tried:" >&2
    printf '  %s\n' "${diff_base_attempts[@]}" >&2
    exit 3
  fi
  echo "diff base ${diff_base} (${diff_base_source})" >&2
fi

cxx_roots=()
cxx_pathspecs=()
while read -r cxx_root cxx_suffix; do
  [[ -n "$cxx_root" ]] || continue
  cxx_pathspecs+=("${cxx_root}/**/*${cxx_suffix}")
  case " ${cxx_roots[*]-} " in
    *" ${cxx_root} "*) ;;
    *) cxx_roots+=("$cxx_root") ;;
  esac
done < <(python3 "$repo_root/scripts/cxx_scope.py" header-graph paths)

clang_config_pathspecs=(
  'scripts/lint/clang-format'
  'scripts/lint/clang-tidy'
  'scripts/lint/clang-tidy-*'
  'scripts/lint/cppcheck*'
)

header_graph_scratch="$(mktemp -d)"
header_graph_path="$header_graph_scratch/graph.json"
header_graph_ready=0
cxx_header_tus_file="$header_graph_scratch/header_tus"
cxx_units_file="$header_graph_scratch/units"

header_graph_cleanup() {
  rm -rf -- "$header_graph_scratch"
}
trap header_graph_cleanup EXIT

require_compile_commands() {
  local compile_commands="$build_dir/compile_commands.json"
  if [[ ! -f "$compile_commands" ]]; then
    echo "changed_cxx_files.sh: $compile_commands is missing, so the translation units behind a header change and the full-tree tidy scope cannot be enumerated; configure $build_dir before asking for them." >&2
    return 3
  fi
  printf '%s\n' "$compile_commands"
}

build_header_graph() {
  local compile_commands status=0
  if ((header_graph_ready == 1)); then
    printf '%s\n' "$header_graph_path"
    return 0
  fi
  compile_commands="$(require_compile_commands)" || return 3
  python3 "$repo_root/scripts/cxx_scope.py" compile-commands include-dirs "$compile_commands" \
    "${cxx_roots[@]}" >"$header_graph_scratch/include_dirs.json" \
    2>"$header_graph_scratch/include_dirs.err" || status=$?
  if ((status == 0)); then
    python3 "$repo_root/scripts/cxx_scope.py" header-graph build "$header_graph_scratch/include_dirs.json" \
      "$compile_commands" "$header_graph_scratch/graph.json" 2>"$header_graph_scratch/graph.err" || status=$?
  fi
  if ((status != 0)); then
    cat "$header_graph_scratch/include_dirs.err" "$header_graph_scratch/graph.err" 2>/dev/null >&2
    echo "changed_cxx_files.sh: the header graph could not be built from $compile_commands (exit $status)." >&2
    return "$status"
  fi
  cat "$header_graph_scratch/graph.err" >&2
  header_graph_ready=1
  printf '%s\n' "$header_graph_path"
}

list_compile_command_units() {
  local graph status=0
  graph="$(build_header_graph)" || status=$?
  if ((status != 0)); then
    return "$status"
  fi
  python3 -c 'import json, sys; [print(unit) for unit in json.load(open(sys.argv[1], encoding="utf-8"))["units"]]' \
    "$graph"
}

run_header_expansion() {
  local graph status=0
  graph="$(build_header_graph)" || status=$?
  if ((status != 0)); then
    return "$status"
  fi
  python3 "$repo_root/scripts/cxx_scope.py" header-tus "$graph" "$@"
}

changed_clang_configuration=()
if ((full_analysis == 0)); then
  while IFS= read -r config_file; do
    [[ -n "$config_file" ]] && changed_clang_configuration+=("$config_file")
  done < <(git diff --name-only "$diff_base" "$head" -- "${clang_config_pathspecs[@]}")
fi
changed_clang_configuration_text="$(IFS=', '; printf '%s' "${changed_clang_configuration[*]}")"

tidy_full_analysis=0
tidy_full_reason=""
files=()
case "$gate" in
  format)
    if ((full_analysis == 1)) || ((${#changed_clang_configuration[@]} > 0)); then
      while IFS= read -r file; do
        files+=("$file")
      done < <(git ls-files -- "${cxx_pathspecs[@]}")
      if ((full_analysis == 1)); then
        echo "format scope: every managed C++ file (${#files[@]}), because the diff base could not be resolved" >&2
      else
        echo "format scope: every managed C++ file (${#files[@]}), because ${changed_clang_configuration_text} changed in ${diff_base}..${head}" >&2
      fi
    else
      while IFS= read -r file; do
        files+=("$file")
      done < <(git diff --name-only "$diff_base" "$head" -- "${cxx_pathspecs[@]}")
    fi
    ;;
  tidy)
    if ((full_analysis == 1)); then
      tidy_full_analysis=1
      tidy_full_reason="--full"
    elif ((${#changed_clang_configuration[@]} > 0)); then
      tidy_full_analysis=1
      tidy_full_reason="${changed_clang_configuration_text} changed in ${diff_base}..${head}"
    else
      while IFS= read -r file; do
        files+=("$file")
      done < <(git diff --name-status -M --diff-filter=ACMR "$diff_base" "$head" -- \
        "${cxx_pathspecs[@]}" |
        awk -F'\t' '$1 != "R100" { print $NF }')
    fi
    ;;
esac

if ((tidy_full_analysis == 1)); then
  units_status=0
  list_compile_command_units >"$cxx_units_file" || units_status=$?
  if ((units_status != 0)); then
    exit "$units_status"
  fi
fi

if ((tidy_full_analysis == 1)); then
  mapfile -t full_tree_units <"$cxx_units_file"
  for file in "${full_tree_units[@]}"; do
    files+=("$file")
  done
  if ((${#files[@]} == 0)); then
    echo "changed_cxx_files.sh: $build_dir/compile_commands.json lists no translation unit under the managed C++ roots, so the full-tree tidy scope is empty; reconfigure $build_dir." >&2
    exit 3
  fi
  echo "tidy scope: every managed C++ translation unit (${#files[@]}), ${tidy_full_reason}" >&2
fi

if ((${#files[@]} == 0)); then
  exit 0
fi

present=()
for file in "${files[@]}"; do
  if [[ -n "$file" && -f "$file" ]]; then
    present+=("$file")
  fi
done

if ((${#present[@]} == 0)); then
  exit 0
fi

if [[ "$gate" != "tidy" ]]; then
  printf '%s\n' "${present[@]}"
  exit 0
fi

sources=()
headers=()
for file in "${present[@]}"; do
  case "$file" in
    *.h | *.hpp) headers+=("$file") ;;
    *) sources+=("$file") ;;
  esac
done

if ((list_sources_only == 1)); then
  if ((${#sources[@]} > 0)); then
    printf '%s\n' "${sources[@]}"
  fi
  exit 0
fi

if ((list_inputs == 1)); then
  tus=()
  if ((${#headers[@]} > 0)); then
    tus_status=0
    run_header_expansion "${headers[@]}" >"$cxx_header_tus_file" || tus_status=$?
    if ((tus_status != 0)); then
      echo "changed_cxx_files.sh: the ${#headers[@]} changed header(s) cannot be resolved to translation units through $build_dir/compile_commands.json." >&2
      exit 4
    fi
    mapfile -t tus <"$cxx_header_tus_file"
  fi
  merged=("${sources[@]}")
  for file in "${tus[@]}"; do
    merged+=("$file")
  done
  if ((${#merged[@]} > 0)); then
    printf '%s\n' "${merged[@]}" | sort -u
  fi
  exit 0
fi

if ((header_filter == 1)); then
  if ((${#headers[@]} == 0)); then
    prefix="$(printf '%s' "$repo_root" | sed 's/[][\.^$*+?(){}|]/\\&/g')"
    root_pattern="$(IFS='|'; printf '%s' "${cxx_roots[*]}")"
    printf '^%s/(%s)/\n' "$prefix" "$root_pattern"
    exit 0
  fi
  patterns=()
  for header in "${headers[@]}"; do
    patterns+=("$(printf '%s' "$header" | sed 's/[][\.^$*+?(){}|]/\\&/g')")
  done
  joined="$(IFS='|'; printf '%s' "${patterns[*]}")"
  printf '(^|/)(%s)$\n' "$joined"
  exit 0
fi

if ((${#headers[@]} == 0)); then
  printf '%s\n' "${sources[@]}"
  exit 0
fi

expanded_file="$cxx_header_tus_file.expanded"
expanded_status=0
run_header_expansion "${headers[@]}" >"$expanded_file" || expanded_status=$?
if ((expanded_status != 0)); then
  exit "$expanded_status"
fi
mapfile -t expanded <"$expanded_file"

if ((${#expanded[@]} == 0)); then
  echo "changed_cxx_files.sh: none of the ${#headers[@]} changed header(s) reaches a translation unit through $build_dir/compile_commands.json; the tidy selection would be empty." >&2
  exit 4
fi

print_unique sources "${expanded[@]}"
