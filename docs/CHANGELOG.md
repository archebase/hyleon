# Changelog

## Unreleased

- build(python): exclude Python bytecode from the hyleon-python wheel and validate every built wheel against its RECORD and native payload in `build_wheel.sh` / `check_wheel.py`, so a malformed release wheel fails packaging before publishing.
- python: resolve registry catalogs during `ATTACH` via `HYLEON_CATALOG_NAME` and `HYLEON_CATALOG_ID` without querying an internal database-list table function, so the embedded SDK still reads table metadata from the catalog server exactly like the Hyleon server.
- engine: parser-extension statement carriers, direct-read helpers, the index-registry table function and the fragment cache metrics table function no longer register in the user-visible catalog; index views and SHOW INDEXES read scalar accessors, replacement scan resolves through a hidden internal catalog, and fragment cache observability uses server logs, EXPLAIN ANALYZE and maintenance results.
- engine: private scalar and macro helpers now live in a hidden internal catalog, so they no longer appear in `duckdb_functions()` or resolve as unqualified SQL calls; internal views, SHOW grammar and compatibility rewrites reference them through that catalog while public Hyleon functions remain visible.
- Track repository architecture, CI, and release-contract changes.

Release notes are published with the corresponding release so the deployed commit and validation evidence remain linked.
