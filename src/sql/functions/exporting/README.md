# COPY export

This module exports query results into formats consumed by robotics and AI tooling: merged MCAP, LeRobotDataset v3.0 and zarr v2.

## Why

Exports are contracts with external readers: LeRobot datasets are opened by the official LeRobot loader, zarr arrays by xarray and zarr clients, and merged MCAP by robotics tools. Exports must produce output those readers accept directly, with stable content and explicit ordering.

## Principles

- Each format follows the external specification, and compatibility is verified with the official readers rather than private expectations.
- Row order is explicit: COPY output does not promise query order, so deterministic frame order comes from an explicit order column selected by the query. Without it, output follows the order rows reach the sink and is not guaranteed.
- Schema mapping is explicit: feature names are the selected column names, unsupported complex types fail loudly, and no implicit renaming or prefixing is added.
- One export writes one self-contained unit, with the metadata the reader needs written alongside the data: one episode for LeRobot, one group for zarr and one merged archive for MCAP.
- Each export replaces its target as a whole instead of appending across runs, so reproducible output starts from an empty target.
- Object storage uses the same Hyleon object-store configuration as the rest of the system; export credentials do not change catalog access.
- Format options and user-facing rules live in the [Reference Manual](../../reference_manual/content/en/sql-language/guides/robotics-export-formats.mdx); verification runs through the repository test suites.
