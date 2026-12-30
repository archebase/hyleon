#!/usr/bin/env python3
"""Checks the Hyleon source layout, namespace and include contracts.

The rules implemented here are:

- public headers live directly under a top-level module include root whose path mirrors the namespace;
- public headers declare no anonymous namespace and no legacy namespace;
- every header basename is unique;
- production code does not include test headers;
- cross-module includes use the full hyleon/ or duckdb/hyleon/ path;
- no physical_ai naming remains in source paths, filenames or declarations;
- production C++ files stay inside the line limits (800 for sources, 500 for headers);
- all C++ headers use #pragma once, except the C ABI header that keeps its C guard.
"""

from __future__ import annotations

import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx")
HEADER_SUFFIXES = (".hpp", ".h")
PRODUCT_MODULES = {"common", "metadata", "pgwire", "server", "serverless", "embedding", "testing"}
EXTENSION_DOMAINS = {"extension", "storage", "operators", "functions", "types", "auth", "media"}

LEGACY_NAMESPACE_PATTERNS = (
    r"namespace\s+duckdb::physical_ai\b",
    r"namespace\s+physical_ai\b",
    r"namespace\s+duckdb\s*\{\s*namespace\s+physical_ai\b",
    r"namespace\s+hyleon::auth\b",
    r"namespace\s+hyleon::internal\b",
    r"namespace\s+hyleon::pgwire::internal\b",
    r"namespace\s+hyleon::pgwire::testing\b",
    r"namespace\s+hyleon::coordinator\b",
    r"namespace\s+hyleon::worker\b",
    r"namespace\s+hyleon::detail\b",
    r"namespace\s+hyleon::physical_ai\b",
    r"namespace\s+hyleon::metadata::sql\b",
    r"namespace\s+duckdb::function_library\b",
    r"namespace\s+duckdb::lance_expr_ir\b",
    r"namespace\s+duckdb::lance_test_probe\b",
    r"namespace\s+duckdb::hyleon_testing\b",
    r"namespace\s+duckdb::testing\b",
    r"namespace\s+hyleon_test\b",
    r"namespace\s+hyleon_testing\b",
    r"namespace\s+stereo\b",
    r"namespace\s+internal\b",
)

PUBLIC_HEADER = re.compile(r"^src/[^/]+/include/(.+)$")
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
LINE_LIMIT_SOURCE = 800
LINE_LIMIT_HEADER = 500


def relative(path: Path) -> str:
    return path.relative_to(ROOT).as_posix()


def source_files():
    for base, _dirs, names in os.walk(SRC):
        for name in sorted(names):
            path = Path(base) / name
            if path.suffix in SOURCE_SUFFIXES + HEADER_SUFFIXES:
                yield path


def all_files():
    for base, _dirs, names in os.walk(SRC):
        for name in sorted(names):
            yield Path(base) / name


def module_of(path: str) -> str:
    parts = path.split("/")
    return parts[1] if len(parts) > 1 else ""


def is_test_path(path: str) -> bool:
    return "/test/" in path or path.startswith("src/testing/")


def header_name(path: str) -> str:
    parts = path.split("/")
    return parts[2] if len(parts) > 2 else ""


def expected_public_namespace(path: str) -> str | None:
    match = PUBLIC_HEADER.match(path)
    if not match:
        return None
    include_path = match.group(1)
    parts = include_path.split("/")
    if parts[:2] == ["hyleon", "common"] and len(parts) >= 4:
        return "hyleon::common::" + parts[2]
    if include_path == "duckdb/hyleon_extension.hpp":
        return "duckdb"
    if parts[:2] == ["duckdb", "hyleon"] and len(parts) >= 4:
        domain = parts[2]
        rest = parts[3:-1]
        if domain == "storage" and rest and rest[0] == "lance":
            if len(rest) == 1:
                return "duckdb::hyleon::storage::lance"
            return "duckdb::hyleon::storage::lance::" + "::".join(rest[1:])
        if domain in ("functions", "operators"):
            if rest:
                return f"duckdb::hyleon::{domain}::" + "::".join(rest)
            return f"duckdb::hyleon::{domain}"
        return "duckdb::hyleon::" + "::".join([domain] + rest)
    if parts[:2] == ["hyleon", "hyleon.h"]:
        return None
    if parts and parts[0] == "hyleon" and len(parts) >= 3:
        module = parts[1]
        if module in PRODUCT_MODULES:
            rest = parts[2:-1]
            base = f"hyleon::{module}"
            return base if not rest else base + "::" + "::".join(rest)
    return None


def private_namespace_allowed(path: str) -> list[str]:
    rel = path[len("src/") :]
    parts = rel.split("/")
    module = parts[0]
    if module in PRODUCT_MODULES:
        base = "hyleon::" + module
    elif module in EXTENSION_DOMAINS:
        base = "duckdb::hyleon::" + module
    else:
        return []
    directories = parts[1:-1]
    values = [base]
    current = base
    for directory in directories:
        current = current + "::" + directory
        values.append(current)
    return values


def declared_namespaces(text: str) -> set[str]:
    found = set()
    for match in re.finditer(r"^\s*namespace\s+([A-Za-z_][\w:]*)", text, re.MULTILINE):
        found.add(match.group(1))
    return found


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", text)


def forward_only_duckdb_blocks(text: str) -> str:
    pattern = re.compile(r"namespace\s+duckdb\s*\{(?:\s*(?:class|struct)\s+[A-Za-z_]\w*\s*;)*\s*\}")
    return pattern.sub("", text)


def check_headers(errors: list[str], headers: list[tuple[Path, str]]):
    names: dict[str, list[str]] = {}
    for path, text in headers:
        rel = relative(path)
        names.setdefault(path.name, []).append(rel)
        stripped = strip_comments(text)
        if re.search(r"^\s*namespace\s*\{", stripped, re.MULTILINE):
            errors.append(f"{rel}: anonymous namespace in a header")
        if path.name != "hyleon.h":
            if not re.search(r"^\s*#\s*pragma\s+once\b", text, re.MULTILINE):
                errors.append(f"{rel}: header has no #pragma once")
            if re.search(r"^\s*#\s*ifndef\s+\w+_HPP\b", text, re.MULTILINE):
                errors.append(f"{rel}: legacy #ifndef header guard")
        for pattern in LEGACY_NAMESPACE_PATTERNS:
            if re.search(pattern, stripped, re.MULTILINE):
                errors.append(f"{rel}: legacy namespace declaration ({pattern})")
        if path.name in ("hyleon.h", "lance_ffi.hpp"):
            continue
        expected = expected_public_namespace(rel)
        if expected is not None:
            found = declared_namespaces(text)
            if expected not in found and not (
                expected.startswith("duckdb::")
                and "duckdb" in found
                and expected[len("duckdb::") :] in found
            ):
                errors.append(
                    f"{rel}: public header path does not match namespace {expected}; found {sorted(found)}"
                )
            continue
        if "/include/" in rel:
            errors.append(
                f"{rel}: public header is not directly under a top-level module include root"
            )
            continue
        if not is_test_path(rel):
            allowed = private_namespace_allowed(rel)
            found = declared_namespaces(text)
            meaningful = {value for value in found if value not in ("duckdb",)}
            if (
                meaningful
                and allowed
                and not any(value in allowed or value.startswith("duckdb") for value in meaningful)
            ):
                errors.append(
                    f"{rel}: private header namespace {sorted(meaningful)} does not match {allowed[-1]}"
                )
    for name, paths in sorted(names.items()):
        if len(paths) > 1:
            errors.append(f"duplicate header basename {name}: {', '.join(paths)}")


def check_names(errors: list[str]):
    for path in all_files():
        rel = relative(path)
        if "physical_ai" in rel.lower():
            errors.append(f"{rel}: physical_ai naming in path")
    for path in source_files():
        rel = relative(path)
        text = read(path)
        if re.search(r"physical_ai|PhysicalAi|PHYSICAL_AI", text):
            errors.append(f"{rel}: physical_ai naming in source text")


def check_includes(errors: list[str], headers: list[tuple[Path, str]], include_roots: list[Path]):
    header_map = {relative(path): path for path, _ in headers}
    known_headers = set(header_map)
    for path, text in [(p, read(p)) for p in source_files()]:
        rel = relative(path)
        includer_module = module_of(rel)
        for line_number, line in enumerate(text.splitlines(), 1):
            match = INCLUDE.match(line)
            if not match:
                continue
            name = match.group(1)
            if name.startswith("duckdb/") and not name.startswith("duckdb/hyleon/"):
                continue
            if name.startswith(("hyleon/", "duckdb/hyleon/")):
                target = None
                for root in include_roots:
                    candidate = root / name
                    if candidate.is_file():
                        target = relative(candidate)
                        break
                if target is None:
                    errors.append(
                        f"{rel}:{line_number}: include {name} is not in a module include root"
                    )
                    continue
            elif name.startswith("."):
                target_path = (path.parent / name).resolve()
                try:
                    target = relative(target_path)
                except ValueError:
                    continue
            else:
                # bare project header names are allowed only inside the module that owns the header
                matches = [candidate for candidate in known_headers if Path(candidate).name == name]
                if not matches:
                    continue
                target = matches[0]
                if module_of(target) != includer_module:
                    errors.append(
                        f"{rel}:{line_number}: cross-module include {name} has no module path prefix"
                    )
                    continue
            if target not in known_headers:
                continue
            if module_of(target) != includer_module:
                if not (name.startswith("hyleon/") or name.startswith("duckdb/hyleon/")):
                    errors.append(
                        f"{rel}:{line_number}: cross-module include {name} is not a full namespace path"
                    )
            if not is_test_path(rel) and is_test_path(target):
                errors.append(f"{rel}:{line_number}: production code includes test header {name}")


def check_limits(errors: list[str]):
    for path in source_files():
        rel = relative(path)
        if is_test_path(rel):
            continue
        if path.suffix not in SOURCE_SUFFIXES + HEADER_SUFFIXES:
            continue
        lines = len(read(path).splitlines())
        limit = LINE_LIMIT_SOURCE if path.suffix in SOURCE_SUFFIXES else LINE_LIMIT_HEADER
        if lines > limit:
            errors.append(f"{rel}: {lines} lines exceeds the {limit}-line limit")


def check_root_namespace(errors: list[str], headers: list[tuple[Path, str]]):
    allowed = {
        "src/extension/hyleon_extension.cpp",
        "src/extension/include/duckdb/hyleon_extension.hpp",
        "src/extension/registration/lance_grammar.cpp",
    }
    for path in source_files():
        rel = relative(path)
        text = strip_comments(read(path))
        if rel in allowed:
            continue
        if "namespace hyleon::" in text or "namespace duckdb::hyleon::" in text:
            continue
        if "namespace duckdb {" in text or "namespace duckdb{" in text:
            remaining = forward_only_duckdb_blocks(text)
            if re.search(r"namespace\s+duckdb\s*\{", remaining):
                errors.append(f"{rel}: duckdb root namespace is reserved for the extension facade")
        if re.search(r"^\s*namespace\s+duckdb::(?!hyleon::)", text, re.MULTILINE):
            errors.append(f"{rel}: declaration in the duckdb root namespace")


def include_roots():
    roots = []
    for base, dirs, _files in os.walk(SRC):
        for name in dirs:
            if name != "include":
                continue
            candidate = Path(base) / name
            rel = relative(candidate)
            if re.match(r"^src/[^/]+/include$", rel):
                roots.append(candidate)
    return sorted(roots)


def main() -> int:
    errors: list[str] = []
    headers = [(path, read(path)) for path in source_files() if path.suffix in HEADER_SUFFIXES]
    check_headers(errors, headers)
    check_names(errors)
    check_includes(errors, headers, include_roots())
    check_limits(errors)
    check_root_namespace(errors, headers)
    if errors:
        for error in errors:
            print(f"namespace-layout: {error}", file=sys.stderr)
        print(f"namespace-layout: {len(errors)} violation(s)", file=sys.stderr)
        return 1
    print("namespace-layout: no violations")
    return 0


if __name__ == "__main__":
    sys.exit(main())
