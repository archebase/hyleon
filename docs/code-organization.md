# Code organization

Hyleon keeps source files organized by technical domain and makes the directory path, C++ namespace and include path agree. These rules are enforced by `scripts/check_namespace_layout.py` through the `hyleon_check_namespace_layout` target.

## Module layout

Product modules use the `hyleon::<module>` namespace and publish headers under `src/<module>/include/hyleon/<module>/`:

| Directory | Namespace | Responsibility |
|-|-|-|
| `src/common` | `hyleon::common` | Text, bytes, JSON, failure model and internal helper catalog |
| `src/metadata` | `hyleon::metadata` | Metadata storage, write policy and partitions |
| `src/pgwire` | `hyleon::pgwire` | Wire protocol, sessions, catalog compatibility and settings |
| `src/server` | `hyleon::server` | Process entry, configuration and engine assembly |
| `src/serverless` | `hyleon::serverless` | Coordinator, worker, task store and pod templates |
| `src/embedding` | `hyleon::embedding` | Embedded library and stable C ABI, `libhyleon.so` |
| `src/testing` | `hyleon::testing` | Shared test support |

DuckDB extension domains use the `duckdb::hyleon::<domain>` namespace and publish headers under `src/<domain>/include/duckdb/hyleon/<domain>/`:

| Directory | Namespace | Responsibility |
|-|-|-|
| `src/extension` | `duckdb::hyleon::extension` | DuckDB extension entry, registration, options, parser and function factories |
| `src/storage` | `duckdb::hyleon::storage::*` | Lance catalog, datasets, transactions, indexes, maintenance, SQL, FFI and Rust |
| `src/operators` | `duckdb::hyleon::operators::*` | Logical and physical operators, pushdown, optimizer extensions and explain |
| `src/functions` | `duckdb::hyleon::functions::<family>` | Scalar/table functions and function library |
| `src/types` | `duckdb::hyleon::types` | Shared column types, geometry and row reads |
| `src/auth` | `duckdb::hyleon::auth` | Roles, privileges and access control |
| `src/media` | `duckdb::hyleon::media` | Codecs, containers, geometry and compression shared by function families |

The facade class `HyleonExtension` stays in the `duckdb` root namespace so DuckDB can load the `hyleon` extension; no other source declares names in the `duckdb` root namespace.

## Namespace and header contract

1. Product modules use `hyleon::<module>`; extension domains use `duckdb::hyleon::<domain>`; shared implementation-only helpers use `::detail` instead of `internal`.
2. Directory paths mirror namespaces, for example `src/storage/lance/catalog` maps to `duckdb::hyleon::storage::lance::catalog` and `src/common/text` maps to `hyleon::common::text`.
3. Public headers live under the module include root and their include path mirrors the namespace. Private headers stay in the module `detail/` tree and are not added to consumer include paths.
4. Every header has a unique basename and uses `#pragma once`. Only `src/embedding/include/hyleon/hyleon.h` keeps its C compatibility guard.
5. Public headers are self-contained and do not include private headers. Anonymous namespaces do not appear in headers.
6. Same-module includes may use a filename or relative path. Cross-module includes always use the full `hyleon/...` or `duckdb/hyleon/...` path; cross-module relative includes are forbidden.
7. Production code does not include test headers. Test seams are declared in `detail/` headers. Test helpers live in `hyleon::testing` and tests keep their `[suite]` tag under a `test/` directory.
8. The shared test namespace is `hyleon::testing`; no other test helper namespace exists.
9. External contracts are unchanged: the 21 `hyleon_*` C ABI functions and Arrow layouts in `hyleon/hyleon.h`, the `lance_*` Rust FFI symbols and `liblance_duckdb_ffi.a`, and SQL function and setting names. The extension name and entry symbols are `hyleon`, `hyleon_init`, `hyleon_version` and `HyleonExtension`.

## Naming

- Types, classes, enums and structs use `PascalCase`.
- Enum class enumerators use `PascalCase` without a `k` prefix.
- Compile-time constants use `kPascalCase`; macros use `UPPER_SNAKE` with a `HYLEON_` or `DUCKDB_` prefix; C ABI and Rust FFI symbols keep their documented `snake_case` names.
- Functions and methods use `PascalCase`; extension registration entry points use `Register*`.
- Namespaces, directories and files use `lower_snake_case`; `export` is spelled `exporting` in paths.
- `clang-tidy` checks constants and enum values through `readability-identifier-naming` in `scripts/lint/clang-tidy`, together with the existing `clang-format` configuration.

## File size

Production `.cpp` files stay at or below 800 lines and production `.hpp` files at or below 500 lines. Split a file by responsibility instead of letting unrelated types or operators accumulate in one translation unit. The `hyleon_check_namespace_layout` target enforces both limits.

## ABI exceptions

`src/embedding/include/hyleon/hyleon.h` has no namespace and keeps its C guard. The Rust FFI declaration header `src/storage/lance/include/duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp` declares `extern "C"` symbols and has no C++ namespace. Every other C++ header follows the path-to-namespace rule.

## Verification

`scripts/check_namespace_layout.py` checks header path and namespace agreement, legacy namespaces, `physical_ai` naming, anonymous namespaces in headers, duplicate header basenames, cross-module include prefixes, production includes of test headers, `#pragma once` usage and production file size limits. The `hyleon_check_namespace_layout` CMake target runs it and is part of `hyleon_check` and the PR check-scripts job.
