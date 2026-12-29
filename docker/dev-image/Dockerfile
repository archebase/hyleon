ARG UBUNTU_BASE_IMAGE=archebase-cr-cn-beijing.cr.volces.com/upstream/ubuntu:24.04@sha256:365720f37b43e82d22a23a14bf0131af316b20cb928778ebee410de92e40bc7d
ARG HYLEON_TOOLS_IMAGE=archebase-cr-cn-beijing.cr.volces.com/dev/hyleon-dev@sha256:fcbb160c35e5b96e2d53a7d9a72284de087756304527b8ed25ba3fd5d7b1e83e
ARG HYLEON_KANIKO_IMAGE=archebase-cr-cn-beijing.cr.volces.com/dev/alloy-devops:20261203-15ce2faa
ARG APT_MIRROR=http://mirrors.tuna.tsinghua.edu.cn/ubuntu
FROM ${HYLEON_TOOLS_IMAGE} AS tools
FROM ${HYLEON_KANIKO_IMAGE} AS kaniko
FROM ${UBUNTU_BASE_IMAGE} AS base

ARG DEBIAN_FRONTEND=noninteractive
ARG APT_MIRROR=http://mirrors.tuna.tsinghua.edu.cn/ubuntu
ARG RUST_TOOLCHAIN=1.96.0
ARG RUSTUP_DIST_SERVER=https://static.rust-lang.org
ARG UV_INDEX_URL=https://pypi.org/simple
ARG UV_DEFAULT_INDEX=https://pypi.org/simple
ARG PIP_INDEX_URL=https://pypi.org/simple
ARG PIP_TRUSTED_HOST=
ARG SCCACHE_VERSION=0.7.7
ARG NODE_VERSION=24.18.0
ARG NODE_DIST_URL=https://nodejs.org/dist

ENV DEBIAN_FRONTEND=${DEBIAN_FRONTEND}

RUN getent group ssl-cert >/dev/null || groupadd --system ssl-cert
RUN dpkg-divert --remove --rename /usr/bin/pg_config >/dev/null 2>&1 || true; \
    rm -f /usr/bin/pg_config.libpq-dev

RUN set -eux; \
    mirror="${APT_MIRROR%/}/"; \
    for f in /etc/apt/sources.list.d/ubuntu.sources /etc/apt/sources.list; do \
      if [ -f "$f" ]; then \
        sed -i -e "s|http://archive.ubuntu.com/ubuntu/|${mirror}|g" \
               -e "s|http://security.ubuntu.com/ubuntu/|${mirror}|g" "$f"; \
      fi; \
    done; \
    apt-get update \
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

COPY --from=tools /usr/local/bin/tosutil /usr/local/bin/tosutil
RUN chmod 0755 /usr/local/bin/tosutil && tosutil version

COPY --from=tools /usr/local/bin/uv /usr/local/bin/uv
RUN chmod 0755 /usr/local/bin/uv && uv --version

ENV UV_INDEX_URL=${UV_INDEX_URL} UV_DEFAULT_INDEX=${UV_DEFAULT_INDEX} \
    PIP_INDEX_URL=${PIP_INDEX_URL} PIP_TRUSTED_HOST=${PIP_TRUSTED_HOST}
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

COPY --from=tools /usr/local/rustup/ /usr/local/rustup/
COPY --from=tools /usr/local/cargo/bin/ /usr/local/cargo/bin/
COPY src/physical_ai/lance/rust-toolchain.toml /tmp/rust-toolchain.toml
RUN set -eux; \
    if ! rustc --version | grep -q " ${RUST_TOOLCHAIN}"; then \
      curl -fLsS --retry 5 --retry-all-errors -o /tmp/rustup-init \
        "${RUSTUP_DIST_SERVER}/rustup/dist/x86_64-unknown-linux-gnu/rustup-init"; \
      chmod +x /tmp/rustup-init; \
      /tmp/rustup-init -y --profile minimal --default-toolchain ${RUST_TOOLCHAIN} --no-modify-path; \
      rm -f /tmp/rustup-init; \
    fi; \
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

COPY --from=tools /opt/cmake/ /opt/cmake/
COPY --from=tools /usr/local/bin/ninja /usr/local/bin/ninja
COPY --from=kaniko /usr/local/bin/kaniko-executor /usr/local/bin/kaniko-executor
RUN set -eux; \
    ln -sf /opt/cmake/bin/cmake /usr/local/bin/cmake; \
    ln -sf /opt/cmake/bin/ctest /usr/local/bin/ctest; \
    ln -sf /opt/cmake/bin/cpack /usr/local/bin/cpack; \
    chmod 0755 /usr/local/bin/kaniko-executor; \
    cmake --version; ctest --version; ninja --version; \
    kaniko-executor version

FROM base AS public
