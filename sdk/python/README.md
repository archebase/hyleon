# hyleon-python

The Python client for Hyleon. It embeds the Hyleon runtime in-process so Python applications can store, query and process multimodal data with SQL without running hyleon-server.

## Principles

- The public API stays small and explicit: connect, SQL, execute and streaming Arrow reads; queries are written in SQL instead of a separate query-builder API.
- The package reads the same Hyleon configuration schema as the server, and SDK-specific arguments only override it, so there is no second configuration model.
- Data access goes through the engine's metadata store and object store, so the SDK and the server share catalogs, permissions and semantics.
- Results are Arrow-first; numpy and pandas are optional conveniences, not core dependencies.
- Large results stream through record batches; materializing a full table is reserved for small results and DDL.
- Release wheels are self-contained, built against the oldest supported glibc, validated before publication, and immutable once published.
- Credentials come from configuration or the deployment environment, never from code or committed files.
- Installation, configuration, usage and error behavior are documented in the [Reference Manual](../../reference_manual/content/en/clients/sdk-api.mdx).
