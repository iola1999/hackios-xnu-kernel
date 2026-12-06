"""Emit a menu label and checks for the APFS blocks that determine it."""

from contextlib import closing
from pathlib import Path
import plistlib
import re
import sys
import zlib

PLIST = "/System/Library/CoreServices/SystemVersion.plist"
BLOCK = 4096
MAX_READ = 32 * 1024
MAX_TOTAL = 1024 * 1024


class MenuImage:
    """Keep the bytes used by the APFS reader, including checkpoint descriptors."""

    def __init__(self, stream, size):
        self.stream = stream
        self.size = size
        self.blocks = {}

    def read(self, offset, length):
        if (min(offset, length) < 0 or offset % BLOCK or length % BLOCK or
                length > MAX_TOTAL or offset + length > self.size):
            raise ValueError("system image read outside the menu probe range")
        self.stream.seek(offset)
        data = self.stream.read(length)
        if len(data) != length:
            raise ValueError("short system image read")
        for start in range(0, length, BLOCK):
            self.blocks[offset + start] = data[start:start + BLOCK]
        if len(self.blocks) * BLOCK > MAX_TOTAL:
            raise ValueError("system version lookup exceeds the 1 MiB menu read budget")
        return data

    def close(self):
        self.stream.close()

    def checks(self):
        region = bytearray()
        start = 0
        for offset, block in sorted(self.blocks.items()):
            if region and (offset != start + len(region) or len(region) == MAX_READ):
                yield start, len(region), zlib.crc32(region)
                region.clear()
            if not region:
                start = offset
            region.extend(block)
        if region:
            yield start, len(region), zlib.crc32(region)


def describe(path):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "hackios-xnu-userland/tools/apfs"))
    from apfs import Container, pick_volume

    with path.open("rb") as stream:
        image = MenuImage(stream, path.stat().st_size)
        with closing(Container(path, image=image)) as container:
            volume = pick_volume(container, None)
            entry = volume.lookup(PLIST)
            inode = volume.inode(entry[0]) if entry else None
            if inode is None or not inode.is_reg or not 0 < inode.size <= MAX_READ:
                raise ValueError("missing or unreadable system version file")
            info = plistlib.loads(inode.contents())
        version = info.get("ProductVersion") if isinstance(info, dict) else None
        build = info.get("ProductBuildVersion") if isinstance(info, dict) else None
        if not (isinstance(version, str) and re.fullmatch(r"[0-9]+(?:\.[0-9]+)*", version)
                and isinstance(build, str) and re.fullmatch(r"[0-9A-Za-z]+", build)):
            raise ValueError("invalid product version or build")
        label = f"iOS {version} ({build})"
        if len(label) > 28:
            raise ValueError("system version exceeds the menu title width")
        return label, list(image.checks())


if __name__ == "__main__":
    try:
        label, checks = describe(Path(sys.argv[1]))
    except Exception as error:
        sys.exit(f"menu system version: {error}")
    print(f'#define IOS_MENU_LABEL "{label}"')
    print("#define IOS_MENU_CHECKS { " + ", ".join(
        f"{{{offset}ull, {size}u, 0x{crc:08x}u}}" for offset, size, crc in checks) + " }")
