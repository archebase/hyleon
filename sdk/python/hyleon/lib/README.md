# Bundled native libraries

Wheels carry the Hyleon runtime library here so that `import hyleon` works after a plain pip install.

## Principles

- Release wheels are self-contained: the native runtime ships in the wheel and is never resolved from the host or the network at import time.
- The library is a build artifact of this repository and is not committed; wheel packaging copies it in from the release build.
- The committed tree stays small and source-only.
