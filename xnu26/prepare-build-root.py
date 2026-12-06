#!/usr/bin/env python3
"""Preserve a copied XNU object cache before building at a different source path."""
import fcntl
import os
from pathlib import Path
import sys
import uuid


def foreign_paths(source, objects):
    marker = objects / ".hackios-source-root"
    if marker.is_file() and marker.read_bytes() != os.fsencode(source):
        return True

    # Old builds have no marker. Make writes absolute object names into each link list.
    for listing in objects.glob("*_ARM64_*/link.filelist"):
        with listing.open("rb") as stream:
            first = stream.readline().rstrip(b"\r\n")
        item = Path(os.fsdecode(first))
        if item.is_absolute() and not item.is_relative_to(listing.parent):
            return True

    # An older clone can have local link lists and still carry another tree's compiler input.
    generated = objects / "san/kasan-denylist-arm64"
    if generated.is_file():
        absolute = {line[4:] for line in generated.read_bytes().splitlines() if line.startswith(b"src:/")}
        inputs = source / "san/memory"
        for name in ("kasan-denylist", "ubsan-denylist", "kasan-denylist-arm64"):
            for line in (inputs / name).read_bytes().splitlines():
                if line.startswith(b"src:./"):
                    suffix = line[5:]
                    if os.fsencode(source) + suffix not in absolute and any(path.endswith(suffix) for path in absolute):
                        return True
    return False


def prepare(source):
    source = source.resolve()
    build = source / "BUILD"
    objects = build / "obj"
    if build.is_symlink() or objects.is_symlink():
        return
    build.mkdir(exist_ok=True)
    with (build / ".hackios-build-root.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if objects.is_dir() and foreign_paths(source, objects):
            backup = build / f"obj.previous-{uuid.uuid4().hex}"
            objects.rename(backup)
            print(f"build-macos.sh: preserved the previous object tree at {backup}", flush=True)
        objects.mkdir(exist_ok=True)
        marker = objects / ".hackios-source-root"
        if not marker.exists():
            marker.write_bytes(os.fsencode(source))


if __name__ == "__main__":
    prepare(Path(sys.argv[1]))
