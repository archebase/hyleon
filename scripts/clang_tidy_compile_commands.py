#!/usr/bin/env python3
"""Build a clang-tidy compilation database from a CMake compilation database.

clang-tidy 18 can read neither the PCH files produced by a newer compiler nor, on macOS, the
current SDK's libc++ headers. This strips the binary PCH flags while keeping the pre-included
header, can add the SDK sysroot and compatible C++ standard library include directories, and can
treat vendored third-party headers as system headers.

usage: clang_tidy_compile_commands.py SOURCE DEST [--sysroot PATH] [--cxx-include PATH]...
       [--vendor-root PATH]
"""

import argparse
import json
import os
import shlex
import sys


def strip_pch(arguments):
    result = []
    index = 0
    while index < len(arguments):
        argument = arguments[index]
        if argument == "-Winvalid-pch":
            index += 1
            continue
        if (
            argument == "-Xclang"
            and index + 3 < len(arguments)
            and arguments[index + 1] == "-include-pch"
            and arguments[index + 2] == "-Xclang"
        ):
            index += 4
            continue
        if argument == "-include-pch" and index + 1 < len(arguments):
            index += 2
            continue
        result.append(argument)
        index += 1
    return result


def is_under(path, directory, root):
    candidate = path if os.path.isabs(path) else os.path.join(directory, path)
    candidate = os.path.normpath(os.path.abspath(candidate))
    return candidate == root or candidate.startswith(root + os.sep)


def mark_vendor_includes(arguments, directory, vendor_root):
    if not vendor_root:
        return arguments
    root = os.path.normpath(os.path.abspath(vendor_root))
    result = []
    index = 0
    while index < len(arguments):
        argument = arguments[index]
        if argument == "-I" and index + 1 < len(arguments):
            path = arguments[index + 1]
            if is_under(path, directory, root):
                result.extend(["-isystem", path])
                index += 2
                continue
        if argument.startswith("-I") and len(argument) > 2:
            path = argument[2:]
            if is_under(path, directory, root):
                result.extend(["-isystem", path])
                index += 1
                continue
        result.append(argument)
        index += 1
    return result


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("source")
    parser.add_argument("destination")
    parser.add_argument("--sysroot")
    parser.add_argument("--cxx-include", action="append", default=[])
    parser.add_argument("--vendor-root")
    args = parser.parse_args()

    try:
        with open(args.source, encoding="utf-8") as handle:
            entries = json.load(handle)
    except (OSError, json.JSONDecodeError) as error:
        print(f"clang_tidy_compile_commands: cannot read {args.source}: {error}", file=sys.stderr)
        return 2

    extra = []
    if args.sysroot:
        extra.extend(["-isysroot", args.sysroot])
    if args.cxx_include:
        extra.append("-nostdinc++")
        for include_dir in args.cxx_include:
            extra.extend(["-isystem", include_dir])

    database = []
    for entry in entries:
        try:
            if "arguments" in entry:
                arguments = list(entry["arguments"])
            else:
                arguments = shlex.split(entry["command"])
            arguments = strip_pch(arguments)
            arguments = mark_vendor_includes(arguments, entry["directory"], args.vendor_root)
            if extra:
                arguments.extend(extra)
            database.append(
                {
                    "directory": entry["directory"],
                    "file": entry["file"],
                    "arguments": arguments,
                }
            )
        except (KeyError, TypeError, ValueError) as error:
            print(
                f"clang_tidy_compile_commands: malformed entry in {args.source}: {error}",
                file=sys.stderr,
            )
            return 2

    try:
        with open(args.destination, "w", encoding="utf-8") as handle:
            json.dump(database, handle, indent=2)
            handle.write("\n")
    except OSError as error:
        print(
            f"clang_tidy_compile_commands: cannot write {args.destination}: {error}",
            file=sys.stderr,
        )
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
