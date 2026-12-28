# Changelog

## Unreleased

- build(python): exclude Python bytecode from the hyleon-python wheel and validate every built wheel against its RECORD and native payload in `build_wheel.sh` / `check_wheel.py`, so a malformed release wheel fails packaging before publishing.
- python: resolve registry catalogs during `ATTACH` via `HYLEON_CATALOG_NAME` and `HYLEON_CATALOG_ID` without querying an internal database-list table function, so the embedded SDK still reads table metadata from the catalog server exactly like the Hyleon server.
- engine: parser-extension statement carriers, direct-read helpers and the index-registry table function no longer register in the catalog; index views and SHOW INDEXES read scalar accessors, while DDL, maintenance, ANALYZE, CREATE INDEX and function-library restore keep unregistered carriers or call C++ directly.
- Track repository architecture, CI, and release-contract changes.

Release notes are published with the corresponding release so the deployed commit and validation evidence remain linked.
