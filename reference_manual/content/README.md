# Manual content

The body of the Hyleon product reference manual, written for engineers using Hyleon and structured after the PostgreSQL manual.

## Why

Readers look up a statement or an operation by page. Content must explain actual behavior and give Chinese and English readers the same information.

## Principles

- Public pages describe Hyleon product behavior only and never mention internal implementation, underlying engine names or provenance.
- Chinese and English pages are written independently, with page paths and file names matching one to one.
- One statement or topic per page, with a consistent structure: syntax, parameters, description, common scenarios, limitations, related pages.
- Examples cover normal paths, parameter combinations and error branches, and results reflect actual execution.
- Examples use the unified `analytics` dataset naming, and error examples state the `SQLSTATE`.
- Navigation, provenance and human annotations live in `_meta/`, generated content in `_generated/`, and both are committed with the pages.
