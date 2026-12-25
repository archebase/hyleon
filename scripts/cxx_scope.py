import json
import os
import re
import shlex
import sys

SEARCH_FLAGS = ("-I", "-isystem", "-iquote", "-idirafter")

INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
PATH_DEFINITION = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cxx_paths.json")

USAGE = (
    "usage: cxx_scope.py compile-commands units COMPILE_COMMANDS [ROOT...] | "
    "cxx_scope.py compile-commands include-dirs COMPILE_COMMANDS [ROOT...] | "
    "cxx_scope.py header-graph build INCLUDE_DIRS_JSON COMPILE_COMMANDS OUTPUT | "
    "cxx_scope.py header-graph paths | "
    "cxx_scope.py header-tus GRAPH HEADER..."
)
COMPILE_COMMANDS_USAGE = (
    "usage: cxx_scope.py compile-commands units COMPILE_COMMANDS [ROOT...] | "
    "cxx_scope.py compile-commands include-dirs COMPILE_COMMANDS [ROOT...]"
)
HEADER_GRAPH_USAGE = (
    "usage: cxx_scope.py header-graph build INCLUDE_DIRS_JSON COMPILE_COMMANDS OUTPUT | "
    "cxx_scope.py header-graph paths"
)
HEADER_TUS_USAGE = "usage: cxx_scope.py header-tus GRAPH HEADER..."

FAILURE_NO_UNIT = 4


def tokens_of(entry):
    arguments = entry.get("arguments")
    if arguments is not None:
        return [str(argument) for argument in arguments]
    try:
        return shlex.split(entry.get("command", ""))
    except ValueError:
        return []


def split_search_flag(token):
    for flag in SEARCH_FLAGS:
        if token == flag:
            return flag, None
        separator = flag + "="
        if token.startswith(separator) and len(token) > len(separator):
            return flag, token[len(separator) :]
        if token.startswith(flag) and len(token) > len(flag):
            return flag, token[len(flag) :]
    return None, None


def search_dirs_of(entry):
    directory = entry.get("directory") or os.getcwd()
    tokens = tokens_of(entry)
    found = []
    index = 0
    while index < len(tokens):
        flag, value = split_search_flag(tokens[index])
        if flag is None:
            index += 1
            continue
        if value is None:
            if index + 1 < len(tokens):
                value = tokens[index + 1]
                index += 2
            else:
                index += 1
            if value is None:
                continue
        else:
            index += 1
        found.append(value)
    return resolve_dirs(found, directory)


def resolve_dirs(values, directory):
    resolved = []
    seen = set()
    for value in values:
        if not value:
            continue
        if not os.path.isabs(value):
            value = os.path.join(directory, value)
        value = os.path.normpath(value)
        if value in seen:
            continue
        seen.add(value)
        resolved.append(value)
    return resolved


def relative(path):
    """The one place a path is normalised.

    realpath, not abspath: an include directory reached through a symlink has to land
    on the same name as a source file reached through its real path, or the header
    drops out of the dependency graph entirely.
    """
    return os.path.relpath(os.path.realpath(path), os.getcwd()).replace(os.sep, "/")


def source_of(entry):
    source = entry.get("file")
    if not source:
        return None
    if not os.path.isabs(source):
        source = os.path.join(entry.get("directory") or os.getcwd(), source)
    if not os.path.isfile(source):
        return None
    return relative(source)


def units_of(compile_commands, roots):
    with open(compile_commands, encoding="utf-8") as handle:
        entries = json.load(handle)
    shared = project_dirs(roots)
    result = {}
    for entry in entries:
        source = source_of(entry)
        if source is None:
            continue
        if roots and not any(source.startswith(f"{root}/") for root in roots):
            continue
        merged = result.setdefault(source, [])
        for directory in search_dirs_of(entry) + shared:
            if directory not in merged:
                merged.append(directory)
    return result


def project_dirs(roots):
    shared = []
    for root in roots or ():
        directory = os.path.normpath(os.path.realpath(root))
        if os.path.isdir(directory) and directory not in shared:
            shared.append(directory)
    return shared


def emit(units):
    document = {source: units[source] for source in sorted(units)}
    json.dump(document, sys.stdout, indent=0, sort_keys=True)
    sys.stdout.write("\n")


def emit_unit_names(units):
    for source in sorted(units):
        print(source)


def run_compile_commands(arguments):
    if len(arguments) < 2 or arguments[0] not in ("units", "include-dirs"):
        print(COMPILE_COMMANDS_USAGE, file=sys.stderr)
        return 2
    mode = arguments[0]
    compile_commands = arguments[1]
    if not os.path.isfile(compile_commands):
        print(
            f"cxx_scope.py compile-commands: {compile_commands} does not exist, "
            "so the translation units are unknown",
            file=sys.stderr,
        )
        return 3
    units = units_of(compile_commands, tuple(arguments[2:]))
    if mode == "include-dirs":
        emit(units)
    else:
        emit_unit_names(units)
    return 0


def load_path_definition(path=PATH_DEFINITION):
    with open(path, encoding="utf-8") as handle:
        document = json.load(handle)
    return (
        tuple(document["roots"]),
        tuple(document["header_suffixes"]),
        tuple(document["source_suffixes"]),
    )


def files_under(roots, suffixes):
    found = set()
    for top in roots:
        if not os.path.isdir(top):
            continue
        for root, _directories, names in os.walk(top):
            for name in names:
                if name.endswith(suffixes):
                    found.add(os.path.join(root, name).replace(os.sep, "/"))
    return found


def includes_of(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            lines = handle.read().splitlines()
    except OSError:
        return []
    found = []
    for line in lines:
        match = INCLUDE.match(line)
        if match is not None:
            found.append(match.group(1))
    return found


def resolver(headers):
    def resolve(name, includer, directories):
        candidates = [os.path.join(os.path.dirname(includer), name)]
        candidates.extend(os.path.join(directory, name) for directory in directories)
        for candidate in candidates:
            candidate = relative(candidate)
            if candidate in headers:
                return candidate
        return None

    return resolve


def load_include_dirs(path):
    with open(path, encoding="utf-8") as handle:
        document = json.load(handle)
    return {
        relative(source): [os.path.normpath(entry) for entry in directories]
        for source, directories in document.items()
    }


def compiled_units(compile_commands, roots):
    with open(compile_commands, encoding="utf-8") as handle:
        entries = json.load(handle)
    units = set()
    for entry in entries:
        source = source_of(entry)
        if source is None:
            continue
        if not any(source.startswith(f"{root}/") for root in roots):
            continue
        units.add(source)
    return units


def build_graph(per_unit, headers, sources, resolve):
    include_graph = {}
    inherited = {}
    pending = list(sources)
    while pending:
        current = pending.pop()
        if current in include_graph:
            continue
        directories = per_unit.get(current) or inherited.get(current) or []
        edges = []
        for name in includes_of(current):
            target = resolve(name, current, directories)
            if target is None or target not in headers:
                continue
            if target not in edges:
                edges.append(target)
            pending.append(target)
            shared = inherited.setdefault(target, [])
            for directory in directories:
                if directory not in shared:
                    shared.append(directory)
        include_graph[current] = edges
    return include_graph


def inverted(include_graph):
    includers = {}
    for includer, included in include_graph.items():
        for target in included:
            includers.setdefault(target, []).append(includer)
    return includers


def emit_paths():
    roots, header_suffixes, source_suffixes = load_path_definition()
    for suffix in header_suffixes + source_suffixes:
        print(f"{' '.join(roots)} {suffix}")


def run_header_graph(arguments):
    if arguments == ["paths"]:
        emit_paths()
        return 0
    if len(arguments) != 4 or arguments[0] != "build":
        print(HEADER_GRAPH_USAGE, file=sys.stderr)
        return 2
    include_dirs, compile_commands, output = arguments[1], arguments[2], arguments[3]
    roots, header_suffixes, _source_suffixes = load_path_definition()
    headers = files_under(roots, header_suffixes)
    resolve = resolver(headers)
    per_unit = load_include_dirs(include_dirs) if os.path.isfile(include_dirs) else {}
    units = compiled_units(compile_commands, roots)
    if not units:
        print(
            f"cxx_scope.py header-graph: {compile_commands} lists no translation unit under "
            f"{', '.join(roots)}, so the header graph has no unit to start from",
            file=sys.stderr,
        )
        return 3
    include_graph = build_graph(per_unit, headers, units, resolve)
    document = {
        "units": sorted(units),
        "includes": include_graph,
        "includers": inverted(include_graph),
    }
    with open(output, "w", encoding="utf-8") as handle:
        json.dump(document, handle, sort_keys=True)
        handle.write("\n")
    print(
        f"cxx_scope.py header-graph: {len(include_graph)} node(s), {len(units)} unit(s)",
        file=sys.stderr,
    )
    return 0


def load_graph(path):
    with open(path, encoding="utf-8") as handle:
        return json.load(handle)


def closure(includers, changed):
    reached = set()
    pending = list(changed)
    while pending:
        current = pending.pop()
        for includer in includers.get(current, ()):
            if includer in reached:
                continue
            reached.add(includer)
            pending.append(includer)
    return reached


def run_header_tus(arguments):
    if len(arguments) < 2:
        print(HEADER_TUS_USAGE, file=sys.stderr)
        return 2
    graph = load_graph(arguments[0])
    changed = {relative(argument) for argument in arguments[1:]}
    known = set(graph["units"])
    selected = (closure(graph["includers"], changed) | changed) & known
    if not selected:
        print(
            f"cxx_scope.py header-tus: the {len(changed)} changed header(s) reach no "
            "translation unit "
            f"through the include directories of the {len(known)} known unit(s)",
            file=sys.stderr,
        )
        return FAILURE_NO_UNIT
    for unit in sorted(selected):
        print(unit)
    return 0


def main():
    arguments = sys.argv[1:]
    if not arguments:
        print(USAGE, file=sys.stderr)
        return 2
    command = arguments[0]
    if command == "compile-commands":
        return run_compile_commands(arguments[1:])
    if command == "header-graph":
        return run_header_graph(arguments[1:])
    if command == "header-tus":
        return run_header_tus(arguments[1:])
    print(USAGE, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
