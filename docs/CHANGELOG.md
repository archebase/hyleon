# Changelog

## Unreleased

- build(python): exclude Python bytecode from the hyleon-python wheel and validate every built wheel against its RECORD and native payload in `build_wheel.sh` / `check_wheel.py`, so a malformed release wheel fails packaging before publishing.
- python: resolve registry catalogs during `ATTACH` via `HYLEON_CATALOG_NAME` and `HYLEON_CATALOG_ID` without querying an internal database-list table function, so the embedded SDK still reads table metadata from the catalog server exactly like the Hyleon server.
- engine: parser-extension statement carriers and direct-read helpers no longer register internal table functions in the catalog; DDL, maintenance, ANALYZE, CREATE INDEX and function-library restore paths use custom operators or direct C++ calls.
- Track repository architecture, CI, and release-contract changes.

Release notes are published with the corresponding release so the deployed commit and validation evidence remain linked.
