# 0002: Reproducible build boundary

Status: accepted

Hyleon builds through the pinned development and CI images, CMake presets, vendored dependency configuration, and the repository verification scripts. Host tools are not an alternate source of release behavior.

The release and deployment paths consume immutable image or archive inputs and record the source revision and digest. Toolchain changes update the relevant image or configuration together with its validation evidence.
