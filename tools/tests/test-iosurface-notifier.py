#!/usr/bin/env python3
"""Exercise the production notifier lifecycle and compare the platform framework's edges."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
KERNEL = TESTS.parents[1] / "xnu/files/iokit/Kernel"
with tempfile.TemporaryDirectory() as scratch:
    tmp = Path(scratch)
    methods = []
    for name, method in (("MiniIOSurface.cpp", "findRef"), ("MiniIOSurface.cpp", "dropRef"),
                         ("MiniIOSurfaceUserClient.inc", "useCountCommon")):
        source = (KERNEL / name).read_text()
        start = source.index(f"\nIOSurfaceRootUserClient::{method}(")
        start = source.rindex("\n", 0, start) + 1
        end = source.index("\n}", start) + 2
        methods.append(source[start:end])
    (tmp / "notifier-ref-methods.inc").write_text("\n".join(methods))
    subprocess.run([os.getenv("CXX", "clang++"), "-std=c++17", "-pthread", "-fsanitize=address,undefined",
                    "-I", str(KERNEL), "-I", str(tmp), str(TESTS / "iosurface-notifier.cpp"),
                    "-o", str(tmp / "lifecycle")], check=True)
    subprocess.run([tmp / "lifecycle"], check=True, timeout=15)
    if sys.platform == "darwin":
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc",
                        str(TESTS / "iosurface-notifier-native.m"), "-framework", "Foundation",
                        "-framework", "IOSurface", "-o", str(tmp / "native")], check=True)
        subprocess.run([tmp / "native"], check=True, timeout=15)
