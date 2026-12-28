# Changelog

## Unreleased

- build(python): exclude Python bytecode from the hyleon-python wheel and validate every built wheel against its RECORD and native payload in `build_wheel.sh` / `check_wheel.py`, so a malformed release wheel fails packaging before publishing.
- python: resolve registry catalogs through the internal `__hyleon_database_list()` engine function after the `hyleon_databases()` table function was removed, keeping the metadata-registry attach path working for the embedded SDK.
- python: resolve catalogs from the metadata registry by name and attach them with HYLEON_CATALOG_ID, so the embedded engine reads table metadata from the catalog server exactly like the Hyleon server.
- Track repository architecture, CI, and release-contract changes.

Release notes are published with the corresponding release so the deployed commit and validation evidence remain linked.
