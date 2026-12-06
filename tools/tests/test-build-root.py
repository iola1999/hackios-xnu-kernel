#!/usr/bin/env python3
"""Check source-tree relocation and the adoption of XNU caches predating the marker."""
import runpy
import shutil
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

prepare = runpy.run_path(str(Path(__file__).resolve().parents[2] / "xnu26/prepare-build-root.py"))["prepare"]


class BuildRootTest(unittest.TestCase):
    def setUp(self):
        parent = tempfile.TemporaryDirectory()
        self.addCleanup(parent.cleanup)
        self.base = Path(parent.name).resolve()
        self.source = self.base / "original"
        self.obj = self.source / "BUILD/obj"
        self.obj.mkdir(parents=True)
        (self.obj / "previous-kernel").write_bytes(b"retained")

    def test_copied_cache_is_preserved_once(self):
        prepare(self.source)
        new = self.base / "new source"
        shutil.copytree(self.source, new)
        with ThreadPoolExecutor(max_workers=2) as executor:
            list(executor.map(prepare, [new, new]))
        saved, = (new / "BUILD").glob("obj.previous-*")
        self.assertEqual((saved / "previous-kernel").read_bytes(), b"retained")
        self.assertEqual((self.obj / "previous-kernel").read_bytes(), b"retained")
        self.assertFalse((new / "BUILD/obj/previous-kernel").exists())
        self.assertEqual((new / "BUILD/obj/.hackios-source-root").read_text(), str(new))

    def test_mixed_legacy_inputs(self):
        inputs = self.source / "san/memory"
        inputs.mkdir(parents=True)
        for name in ("kasan-denylist", "ubsan-denylist", "kasan-denylist-arm64"):
            (inputs / name).write_bytes(b"src:./osfmk/kern/clock.c\n")
        generated = self.obj / "san/kasan-denylist-arm64"
        generated.parent.mkdir()
        generated.write_text(f"src:{self.source}/osfmk/kern/clock.c\nsrc:/SDK/other.c\n")
        prepare(self.source)
        self.assertTrue((self.obj / "previous-kernel").is_file())
        generated.write_text(f"src:{self.base}/former/osfmk/kern/clock.c\n")
        prepare(self.source)
        self.assertFalse((self.obj / "previous-kernel").exists())

    def test_legacy_link_list(self):
        variant = self.obj / "DEVELOPMENT_ARM64_BCM2837"
        variant.mkdir()
        (variant / "link.filelist").write_text(str(self.base / "former/BUILD/obj/component.o") + "\n")
        prepare(self.source)
        self.assertFalse((self.obj / "previous-kernel").exists())

    def test_external_cache_is_preserved(self):
        other = self.base / "explicit-cache"
        self.obj.rename(other)
        self.obj.symlink_to(other, target_is_directory=True)
        prepare(self.source)
        self.assertTrue(self.obj.is_symlink())
        self.assertFalse((other / ".hackios-source-root").exists())


if __name__ == "__main__":
    unittest.main()
