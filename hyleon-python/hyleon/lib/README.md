# Bundled native libraries

Wheels carry the Hyleon runtime library here as `libhyleon.so` (or
`libduckdb.so`) so that `import hyleon` works after a plain pip install.
The library is not committed: it is hundreds of MiB and must come from the
Hyleon release package. `scripts/build_wheel.sh` copies it in before building
the wheel.
