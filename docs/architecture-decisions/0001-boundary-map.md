# 0001: Keep the query and storage boundaries explicit

Status: accepted (existing decision; only the index location changed here)

Hyleon keeps PostgreSQL wire/session behavior, DuckDB planning/execution, metadata store records and Lance dataset storage as separate documented boundaries. Physical AI operators extend the query plan at the engine boundary instead of introducing a second request path.

This makes SQL and protocol compatibility testable at `src/pgwire/test/` and `integration_test/regress/`, while metadata and data-plane behavior can be verified in their own tests. New cross-boundary behavior must update the architecture map and the relevant glossary term.

See the [architecture map](../architecture/overview.md) and [contract index](../contracts/README.md) for
current implementation entry points. This is a short record of an existing boundary, not a new
architecture proposal, and it does not add a sync service or deployment plan.
