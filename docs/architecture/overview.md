# Hyleon architecture

Hyleon is a PostgreSQL-wire analytical server for multimodal data. A client connects to the `src/pgwire` session layer, which classifies and executes SQL through DuckDB's engine. The catalog records table identity and location in the metadata store; table data remains in Lance datasets. Physical AI functions and operators extend the same plan with image, video, perception, quality and model operations.

## Boundaries

| Boundary | Code entry | Contract and verification |
|---|---|---|
| PostgreSQL wire and sessions | `src/pgwire/` | PostgreSQL messages and SQLSTATE; `src/pgwire/test/`, `integration_test/regress/sql/session.sql` |
| Server lifecycle and configuration | `src/hyleon_server/`, `integration_test/regress/deployments/` | Start, bind and health behavior; `scripts/instance.sh` |
| Catalog and metadata | `src/metadata/` | Object identity, location, lifecycle state (live, dropped, purged), index rows, statistics retention and transaction metadata; `src/metadata/test/`, `integration_test/regress/sql/catalog*.sql` |
| Lance data plane and pushdown | `src/physical_ai/lance/` | Dataset versions, scans and ExecIR; `integration_test/regress/sql/exec_pushdown_*.sql` |
| Physical AI functions | `src/physical_ai/blob/`, `image/`, `video/`, `perception/`, `quality/`, `stereo/` | SQL-visible multimodal functions; matching tests under each component |
| Function libraries | `sdk/`, `src/physical_ai/function_library/` | C API package and registration digest; `integration_test/library/` |

## Request path

1. `hyleon-server` accepts a PostgreSQL connection and creates a session.
2. The session parses the message and hands SQL to DuckDB's planner and executor.
3. Catalog operations use the metadata store to resolve table identity and dataset location.
4. Scans and eligible sub-plans run against Lance; Physical AI operators stay in the same query plan.
5. Results and errors return through the PostgreSQL wire layer.

Follow [GLOSSARY.md](../../GLOSSARY.md) for terminology and the [contract index](../contracts/README.md) for
interface entry points. Accepted boundary decisions are listed as 0001–0003 in the
[architecture index](README.md). These documents describe the current implementation and do not
replace design proposals frozen in their own tasks.
