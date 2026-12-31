# Generated content

This directory holds reference manual content generated from statement mappings, syntax and verified results, committed with the repository.

## Why

Generated content produces the same pages from the same input. The published build does not need to reconnect to a database or compile the server.

## Principles

- Generated content is never edited by hand; change the generation source or script and regenerate.
- The same input must produce byte-identical output, with no timestamps, network access or other nondeterministic factors.
- Examples, function descriptions and configuration snapshots must come from real verification results; unverified parts are marked explicitly and never invented.
- Generated pages follow the same product wording as handwritten pages.
- When coverage or drift checks fail, fix the generation source instead of bypassing the check.
