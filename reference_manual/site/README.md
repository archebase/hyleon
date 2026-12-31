# Hyleon reference manual site

Static site that builds and publishes the Hyleon Reference Manual.

## Why

The manual is a product surface. The site turns committed content into a searchable, version-stamped manual that builds in CI and publishes to GitHub Pages.

## Principles

- Content and site are one deliverable under `reference_manual/`; the site reads content from `reference_manual/content` and keeps no duplicate copy.
- Public pages describe Hyleon only and never expose internal engine names or implementation details.
- Generated pages come from committed sources and verification data; checks fail when they drift.
- Prefer static output and build-time processing over client-side JavaScript or runtime dependencies.
- Keep the published artifact within the hosting limit and make builds deterministic.
- Build, check, and publish through the package scripts and `.github/workflows/reference-manual.yml`.
