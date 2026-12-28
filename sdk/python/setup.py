"""Setuptools entry point.

The package is pure Python, but it carries a platform-specific native library,
so the wheel must not be tagged py3-none-any. The platform tag is the manylinux
baseline the release build enforces (glibc 2.36,
GLIBCXX 3.4.30, CXXABI 1.3.13); pip then refuses to install on an older glibc
instead of failing with an unresolved symbol at import time.

The release version is stamped into hyleon/_version.py by scripts/build_wheel.sh;
this file only supplies the wheel tags.
"""

import os
import re

from setuptools import setup
from wheel.bdist_wheel import bdist_wheel

DEFAULT_PLATFORM_TAG = "manylinux_2_36_x86_64"


def platform_tag():
    value = os.environ.get("HYLEON_PYTHON_PLATFORM_TAG", DEFAULT_PLATFORM_TAG)
    if not re.match(r"^(manylinux_[0-9]+_[0-9]+|linux)_[a-z0-9_]+$", value):
        raise SystemExit(f"HYLEON_PYTHON_PLATFORM_TAG is not a supported platform tag: {value}")
    return value


class PlatformWheel(bdist_wheel):
    def finalize_options(self):
        super().finalize_options()
        self.root_is_pure = False

    def get_tag(self):
        _python, _abi, _platform = super().get_tag()
        return "py3", "none", platform_tag()


setup(cmdclass={"bdist_wheel": PlatformWheel})
