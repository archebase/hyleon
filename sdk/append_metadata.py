#!/usr/bin/env python3
"""Makes a compiled shared library loadable as an Hyleon function library.

The engine accepts a shared library only when it ends with a 512-byte metadata footer: eight
32-byte fields followed by the signature, which an unsigned library leaves empty.

    python3 append_metadata.py libmcap.so            # in place
    python3 append_metadata.py libmcap.so --platform osx_arm64 --api v1.5.6
"""

import argparse
import sys

SIGNATURE_SIZE = 256
FIELD_SIZE = 32
MAGIC = "4"
ABI = "C_STRUCT"

DEFAULT_PLATFORMS = {
    ("darwin", "arm64"): "osx_arm64",
    ("darwin", "x86_64"): "osx_amd64",
    ("linux", "x86_64"): "linux_amd64",
    ("linux", "aarch64"): "linux_arm64",
}


def platform_name() -> str:
    import platform as host

    key = (host.system().lower(), host.machine().lower())
    if key not in DEFAULT_PLATFORMS:
        raise SystemExit(f"cannot name this platform: {key}; pass --platform")
    return DEFAULT_PLATFORMS[key]


def field(text: str) -> bytes:
    encoded = text.encode()[: FIELD_SIZE - 1]
    return encoded + b"\x00" * (FIELD_SIZE - len(encoded))


def footer(platform: str, api_version: str, library_version: str) -> bytes:
    return (
        b"".join(
            [
                field(""),
                field(""),
                field(""),
                field(ABI),
                field(library_version),
                field(api_version),
                field(platform),
                field(MAGIC),
            ]
        )
        + b"\x00" * SIGNATURE_SIZE
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library")
    parser.add_argument("--platform", default=None)
    parser.add_argument(
        "--api", default="v1.5.6", help="the engine's C API version this was built for"
    )
    parser.add_argument("--library-version", default="0.1.0")
    parser.add_argument("--output", default=None)
    arguments = parser.parse_args()

    platform = arguments.platform or platform_name()
    with open(arguments.library, "rb") as handle:
        payload = handle.read()
    if len(payload) < 1:
        print(f"{arguments.library} is empty", file=sys.stderr)
        return 1
    payload += footer(platform, arguments.api, arguments.library_version)
    output = arguments.output or arguments.library
    with open(output, "wb") as handle:
        handle.write(payload)
    print(f"{output}: {len(payload)} bytes, platform {platform}, api {arguments.api}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
