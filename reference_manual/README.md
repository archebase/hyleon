# Hyleon Reference Manual

The product reference manual for Hyleon, structured after the PostgreSQL manual.

Manual content and the site live in the same directory because they are one deliverable: the content decides what readers see, and the site decides how it is presented and published.

- `content/`: Chinese and English pages, manual metadata and generated content
- `site/`: the site, its generator and checks

## Principles

- Content and site are reviewed and released together, never as separately maintained copies.
- Public pages describe Hyleon product behavior only and never expose internal implementation or provenance.
- Generated content is reproducible and comes from committed metadata and verified results.
- The published build depends on Node only, not on the C++ build, a database or external services.
