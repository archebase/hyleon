ARG UBUNTU_BASE_IMAGE=ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
ARG HYLEON_TOOLS_IMAGE=archebase-cr-cn-beijing.cr.volces.com/dev/hyleon-dev:20261228-4a649120ef0a
FROM ${HYLEON_TOOLS_IMAGE} AS tools
FROM ${UBUNTU_BASE_IMAGE} AS base

ARG DEBIAN_FRONTEND=noninteractive
ARG RUST_TOOLCHAIN=1.96.0
ARG RUSTUP_DIST_SERVER=https://static.rust-lang.org
ARG UV_INDEX_URL=https://pypi.org/simple
ARG UV_DEFAULT_INDEX=https://pypi.org/simple
ARG SCCACHE_VERSION=0.7.7
ARG NODE_VERSION=24.18.0
ARG NODE_DIST_URL=https://nodejs.org/dist

ENV DEBIAN_FRONTEND=${DEBIAN_FRONTEND}

RUN getent group ssl-cert >/dev/null || groupadd --system ssl-cert
RUN dpkg-divert --remove --rename /usr/bin/pg_config >/dev/null 2>&1 || true; \
    rm -f /usr/bin/pg_config.libpq-dev

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      bison \
      build-essential \
      ca-certificates \
      clang \
      clang-format \
      clang-tidy \
      clang-tools-18 \
      cmake \
      cppcheck \
      curl \
      flex \
      gcovr \
      git \
      libclang-rt-18-dev \
      lld \
      llvm-18 \
      nasm \
      ninja-build \
      pkg-config \
      postgresql-16 \
      postgresql-client-16 \
      postgresql-server-dev-16 \
      python3 \
      python3-venv \
      sccache \
      unzip \
      zip \
      zstd \
 && rm -rf /var/lib/apt/lists/*

RUN ln -sf /usr/lib/postgresql/16/lib/pgxs/src/test/regress/pg_regress /usr/local/bin/pg_regress \
 && pg_regress --version

ARG TOSUTIL_VERSION=4.1.2
RUN set -eux; \
    url="https://github.com/volcengine/tosutil/releases/download/v${TOSUTIL_VERSION}/tosutil-linux-amd64.zip"; \
    curl -fLsS --retry 5 --retry-all-errors --connect-timeout 20 --max-time 300 -o /tmp/tosutil.zip "$url"; \
    printf '%s  %s\n' "40bbb4636b0182715b9832310463be7ba58f9b1db26a7aa008cd2e873e5c9310" /tmp/tosutil.zip | sha256sum -c -; \
    unzip -q /tmp/tosutil.zip -d /tmp/tosutil; \
    printf '%s  %s\n' "9dc5a5eceef78522fc68ed8c1d2a52841a354c848d8330428073bee5e72dfe6c" /tmp/tosutil/tosutil-linux-amd64/tosutil | sha256sum -c -; \
    install -m 0755 /tmp/tosutil/tosutil-linux-amd64/tosutil /usr/local/bin/tosutil; \
    rm -rf /tmp/tosutil.zip /tmp/tosutil; \
    tosutil version

RUN set -eux; \
    curl -fLsS --retry 5 --retry-all-errors --connect-timeout 20 --max-time 600 \
      -o /tmp/uv-install.sh https://astral.sh/uv/install.sh; \
    test -s /tmp/uv-install.sh; \
    env UV_UNMANAGED_INSTALL=/usr/local/bin UV_NO_MODIFY_PATH=1 sh /tmp/uv-install.sh; \
    test -x /usr/local/bin/uv

ARG UV_INDEX_URL
ARG UV_DEFAULT_INDEX
ENV UV_INDEX_URL=${UV_INDEX_URL} UV_DEFAULT_INDEX=${UV_DEFAULT_INDEX}
RUN set -eux; \
    UV_TOOL_BIN_DIR=/usr/local/bin uv tool install --force "ruff==0.17.6"; \
    ruff --version

COPY integration_test/driver/ /tmp/pgwire-driver/
RUN set -eux; \
    cd /tmp/pgwire-driver; \
    UV_PROJECT_ENVIRONMENT=/opt/pgwire-test-venv uv sync --frozen; \
    test -x /opt/pgwire-test-venv/bin/pytest; \
    rm -rf /tmp/pgwire-driver

ENV RUSTUP_HOME=/usr/local/rustup \
    CARGO_HOME=/usr/local/cargo \
    PATH=/usr/local/cargo/bin:/usr/lib/postgresql/16/bin:/usr/local/bin:$PATH \
    RUSTUP_DIST_SERVER=${RUSTUP_DIST_SERVER}
ENV RUSTUP_UPDATE_ROOT=${RUSTUP_DIST_SERVER}/rustup

COPY src/physical_ai/lance/rust-toolchain.toml /tmp/rust-toolchain.toml
RUN set -eux; \
    curl -fLsS --retry 5 --retry-all-errors -o /tmp/rustup-init \
      "${RUSTUP_DIST_SERVER}/rustup/dist/x86_64-unknown-linux-gnu/rustup-init"; \
    chmod +x /tmp/rustup-init; \
    /tmp/rustup-init -y --profile minimal --default-toolchain ${RUST_TOOLCHAIN} --no-modify-path; \
    rm -f /tmp/rustup-init; \
    channel="$(sed -n 's/^channel *= *"\([^"]*\)".*/\1/p' /tmp/rust-toolchain.toml)"; \
    components="$(sed -n 's/^components *= *\[\(.*\)\].*/\1/p' /tmp/rust-toolchain.toml | tr -d ' "' | tr ',' ' ')"; \
    test -n "$channel"; \
    test -n "$components"; \
    rustup component add --toolchain "$channel" $components; \
    rustup component list --installed; \
    rustc --version; \
    rm -f /tmp/rust-toolchain.toml

ARG SCCACHE_VERSION
RUN set -eux; \
    if ! sccache --version | grep -q " ${SCCACHE_VERSION}"; then \
      url="https://github.com/mozilla/sccache/releases/download/v${SCCACHE_VERSION}/sccache-v${SCCACHE_VERSION}-x86_64-unknown-linux-musl.tar.gz"; \
      curl -fL --retry 3 --retry-all-errors --connect-timeout 20 "$url" -o /tmp/sccache.tgz; \
      tar xzf /tmp/sccache.tgz -C /tmp; \
      install -m 0755 "/tmp/sccache-v${SCCACHE_VERSION}-x86_64-unknown-linux-musl/sccache" /usr/local/bin/sccache; \
      rm -rf /tmp/sccache.tgz "/tmp/sccache-v${SCCACHE_VERSION}-x86_64-unknown-linux-musl"; \
    fi; \
    sccache --version

ARG NODE_VERSION
ARG NODE_DIST_URL
RUN set -eux; \
    curl -fLsS --retry 5 --retry-all-errors --connect-timeout 20 \
      -o /tmp/node.tar.xz "${NODE_DIST_URL}/v${NODE_VERSION}/node-v${NODE_VERSION}-linux-x64.tar.xz"; \
    tar xJf /tmp/node.tar.xz -C /usr/local --strip-components=1; \
    rm -f /tmp/node.tar.xz; \
    node --version; \
    npm --version

COPY docker/vcpkg-fetch-asset /usr/local/bin/vcpkg-fetch-asset
RUN chmod +x /usr/local/bin/vcpkg-fetch-asset

ARG HYLEON_DUCKDB_REVISION=unknown
ARG HYLEON_VCPKG_REVISION=unknown

COPY vendor/vcpkg/ /opt/vendor/vcpkg/
COPY vendor/duckdb/ /opt/vendor/duckdb/
RUN rm -f /opt/vendor/duckdb/.git \
 && printf 'duckdb=%s\nvcpkg=%s\n' "$HYLEON_DUCKDB_REVISION" "$HYLEON_VCPKG_REVISION" > /opt/vendor/revisions

ENV X_VCPKG_ASSET_SOURCES="clear;x-script,bash /usr/local/bin/vcpkg-fetch-asset {url} {dst}"

RUN set -eux; \
    metadata=/opt/vendor/vcpkg/scripts/vcpkg-tool-metadata.txt; \
    test -f "$metadata"; \
    tag="$(sed -n 's/^VCPKG_TOOL_RELEASE_TAG=//p' "$metadata")"; \
    sha="$(sed -n 's/^VCPKG_GLIBC_SHA=//p' "$metadata")"; \
    test -n "$tag"; \
    test -n "$sha"; \
    timeout 900 vcpkg-fetch-asset \
      "https://github.com/microsoft/vcpkg-tool/releases/download/${tag}/vcpkg-glibc" \
      /opt/vendor/vcpkg/vcpkg; \
    printf '%s  %s\n' "$sha" /opt/vendor/vcpkg/vcpkg | sha512sum -c -; \
    chmod +x /opt/vendor/vcpkg/vcpkg; \
    /opt/vendor/vcpkg/vcpkg version

ENV VCPKG_ROOT=/opt/vendor/vcpkg \
    VCPKG_DEFAULT_BINARY_CACHE=/opt/vcpkg-cache \
    VCPKG_DOWNLOADS=/opt/vcpkg-downloads
RUN mkdir -p "$VCPKG_DEFAULT_BINARY_CACHE" "$VCPKG_DOWNLOADS"

COPY --from=tools /opt/vcpkg-cache/ /opt/vcpkg-cache/
COPY vcpkg.json vcpkg-configuration.json /opt/hyleon-manifest/
RUN set -eux; \
    /opt/vendor/vcpkg/vcpkg install \
      --x-manifest-root=/opt/hyleon-manifest \
      --x-install-root=/tmp/vcpkg_installed \
      --triplet=x64-linux-release \
      --clean-after-build; \
    rm -rf /tmp/vcpkg_installed

COPY cmake/hyleon_extensions.cmake /opt/out-of-tree-fetch/cmake/hyleon_extensions.cmake
COPY scripts/fetch_out_of_tree_extensions.sh /opt/out-of-tree-fetch/scripts/fetch_out_of_tree_extensions.sh
RUN set -eux; \
    mkdir -p /opt/out-of-tree-fetch/vendor /opt/out-of-tree; \
    ln -sfn /opt/vendor/duckdb /opt/out-of-tree-fetch/vendor/duckdb; \
    /opt/out-of-tree-fetch/scripts/fetch_out_of_tree_extensions.sh /opt/out-of-tree; \
    rm -rf /opt/out-of-tree-fetch
ENV DUCKDB_HTTPFS_DIRECTORY=/opt/out-of-tree/httpfs

RUN printf 'rust=%s\nsccache=%s\nnode=%s\n' \
      "${RUST_TOOLCHAIN}" "${SCCACHE_VERSION}" "${NODE_VERSION}" > /etc/hyleon-dev-image

WORKDIR /work
CMD ["bash"]

ARG CMAKE_VERSION=4.3.3
ARG CMAKE_SHA512=1bb70ffebb107d2e72298b11aa90505bda78b04e70ad46d40239986e493d62b5dd01d82c2178e2495b333e6a3d24e3585a27482bb3e5cb10c45ca41877c38e90
ARG NINJA_VERSION=1.13.2
ARG NINJA_SHA512=714b900cf10b7ecb1b641c91f4ef696250c64984e5955a8088e4a538d6e8077f43e55f6da47efcedbe316c68d51a9e98feff51734eb0eac1b17aa85af5698753
RUN set -eux; \
    curl -fLsS --retry 5 --retry-all-errors --connect-timeout 20 --max-time 600 -o /tmp/cmake.tar.gz "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz"; \
    printf '%s  %s\n' "$CMAKE_SHA512" /tmp/cmake.tar.gz | sha512sum -c -; \
    mkdir -p /opt/cmake; \
    tar -xzf /tmp/cmake.tar.gz --strip-components=1 -C /opt/cmake; \
    ln -sf /opt/cmake/bin/cmake /usr/local/bin/cmake; \
    ln -sf /opt/cmake/bin/ctest /usr/local/bin/ctest; \
    ln -sf /opt/cmake/bin/cpack /usr/local/bin/cpack; \
    curl -fLsS --retry 5 --retry-all-errors --connect-timeout 20 --max-time 300 -o /tmp/ninja.zip "https://github.com/ninja-build/ninja/releases/download/v${NINJA_VERSION}/ninja-linux.zip"; \
    printf '%s  %s\n' "$NINJA_SHA512" /tmp/ninja.zip | sha512sum -c -; \
    mkdir -p /tmp/ninja; unzip -q /tmp/ninja.zip -d /tmp/ninja; \
    install -m 0755 /tmp/ninja/ninja /usr/local/bin/ninja; \
    rm -rf /tmp/cmake.tar.gz /tmp/ninja.zip /tmp/ninja; \
    cmake --version; ctest --version; ninja --version

FROM base AS public
