# Third-party notices

Hyleon is licensed under Apache-2.0. This file lists the direct third-party components used by the
repository; each component remains under its own license. See the linked lockfiles and upstream
projects for transitive dependencies and full license texts. Binary releases must reproduce the
license texts and notices required by those licenses.

## Native libraries

The native build resolves these ports through vcpkg.

| Component | License | Notes |
| --- | --- | --- |
| curl | curl AND ISC AND BSD-3-Clause | HTTP client |
| FFmpeg | LGPL-2.1-or-later; GPL when built with the x264 feature | Video and image codecs |
| libpq | PostgreSQL | PostgreSQL metadata store |
| OpenSSL | Apache-2.0 | TLS |
| Protocol Buffers | BSD-3-Clause | gRPC serialization |
| gRPC | Apache-2.0 | Remote procedure calls |
| tomlplusplus | MIT | TOML configuration |
| x264 | GPL-2.0-or-later | H.264 encoding for fMP4 segments |

The ffmpeg port enables the x264 feature. In vcpkg, that feature depends on the ffmpeg gpl feature,
and vcpkg states that the resulting libraries and binaries are under GPL. Hyleon calls libx264
through `avcodec_find_encoder_by_name` when it encodes fMP4 segments. A binary distribution that
includes this build has to satisfy the GPL obligations; resolve this before publishing binaries.

## Vendored source

| Component | License | Notes |
| --- | --- | --- |
| DuckDB | MIT | `vendor/duckdb` submodule |
| vcpkg | MIT | `vendor/vcpkg` build tool |

## Rust crates

The Rust graph in `src/physical_ai/lance/Cargo.lock` is limited to crates.io packages.
`scripts/check_rust_dependency_policy.py` gates provenance and licenses against
`scripts/rust-dependency-policy.toml`. Allowed licenses are 0BSD, Apache-2.0,
Apache-2.0 WITH LLVM-exception, BSD-2-Clause, BSD-3-Clause, BSL-1.0, CC0-1.0,
CDLA-Permissive-2.0, ISC, MIT, MIT-0, MPL-2.0, Unicode-3.0, Unlicense and Zlib. The policy has one
exception: aws-lc-sys 0.38.0 ships components under ISC, Apache-2.0 and the OpenSSL license.

## Python package

`hyleon-python` declares these dependencies in `hyleon-python/pyproject.toml`:

| Component | License | Notes |
| --- | --- | --- |
| pyarrow | Apache-2.0 | Required runtime dependency |
| numpy | BSD-3-Clause AND 0BSD AND MIT AND Zlib AND CC0-1.0 | Optional `numpy` extra |
| pandas | BSD-3-Clause | Optional `pandas` extra |
| pytest | MIT | Test extra |
| setuptools | MIT | Build backend |
| wheel | MIT | Build backend |

## Reference manual tooling

`reference-manual/site` builds the reference manual. These direct npm dependencies are not linked
into the server; their transitive licenses are recorded in `reference-manual/site/package-lock.json`.

| Component | License |
| --- | --- |
| @astrojs/starlight | MIT |
| astro | MIT |
| ebnf2railroad | MIT |
| sharp | Apache-2.0 |
| starlight-links-validator | MIT |
| yaml | ISC |

