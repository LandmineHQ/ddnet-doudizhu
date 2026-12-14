"""Tests for tools/doudizhu/package_assets.py.

The tests build their own inputs in a temporary directory, so they neither need
the real 80 skins nor a compiled server. The PNG files are valid headers only: the
packager checks the signature, the IHDR chunk and the canvas size, which is what a
wrong generator produces, and it deliberately does not decode pixels.
"""

from __future__ import annotations

import hashlib
import struct
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "doudizhu"))

import package_assets as pa  # noqa: E402

# A manifest source with the same shape as the real one: the packager derives the
# expected names from `s_apButtonLabels`, so a small source is enough to test the
# packaging rules without depending on the shipping list.
SOURCE = """
const char *const s_apButtonLabels[] = {
	"ready", "bid1", "play", "pass", "ai", "human", "load", "confirm"};
"""


def manifest_names() -> list[str]:
    labels = ("ready", "bid1", "play", "pass", "ai", "human", "load", "confirm")
    names = [f"ddz1_{rank}{suit}" for suit in ("s", "h", "c", "d") for rank in ("3", "4", "5", "6", "7", "8", "9", "10", "j", "q", "k", "a", "2")]
    names += ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_transparent", "ddz1_button"]
    names += [f"ddz1_button_{label}" for label in labels]
    names += [f"ddz1_button_zh_{label}" for label in labels]
    return names


def png_bytes(width: int = 512, height: int = 256) -> bytes:
    """A minimal but structurally valid PNG: signature and IHDR plus an empty IDAT."""
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    ihdr_chunk = struct.pack(">I", len(ihdr)) + b"IHDR" + ihdr + struct.pack(">I", zlib.crc32(b"IHDR" + ihdr) & 0xFFFFFFFF)
    return b"\x89PNG\r\n\x1a\n" + ihdr_chunk


class PackageAssetsTest(unittest.TestCase):
    def setUp(self) -> None:
        self._temporary = tempfile.TemporaryDirectory()
        self.root = Path(self._temporary.name)
        self.source = self.root / "resources.cpp"
        self.source.write_text(SOURCE, encoding="utf8")
        self.skins = self.root / "skins"
        self.skins.mkdir()
        self.map_path = self.root / "doudizhu.map"
        self.map_path.write_bytes(b"DDNet map placeholder" * 64)
        self.output = self.root / "out" / "doudizhu-assets.zip"
        for name in manifest_names():
            (self.skins / f"{name}.png").write_bytes(png_bytes())

    def tearDown(self) -> None:
        self._temporary.cleanup()

    def package(self, **overrides) -> pa.PackageResult:
        arguments = {
            "map_path": self.map_path,
            "skins_dir": self.skins,
            "output": self.output,
            "source": self.source,
        }
        arguments.update(overrides)
        return pa.package_assets(**arguments)

    # ---- the happy path ---------------------------------------------------
    def test_writes_map_and_every_skin(self) -> None:
        result = self.package()
        self.assertEqual(result.skin_count, len(manifest_names()))
        self.assertEqual(len(result.members), len(manifest_names()) + 1)
        self.assertEqual(result.output, self.output)
        self.assertTrue(self.output.is_file())
        self.assertEqual(result.sha256, hashlib.sha256(self.output.read_bytes()).hexdigest())

        with zipfile.ZipFile(self.output) as archive:
            self.assertIsNone(archive.testzip())
            self.assertEqual(sorted(archive.namelist()), sorted(result.members))
            self.assertIn(pa.MAP_MEMBER, archive.namelist())
            self.assertIn("data/skins/ddz1_back.png", archive.namelist())
            # Every member is a regular file with the fixed timestamp, so nothing
            # depends on the build machine's clock or umask.
            for info in archive.infolist():
                self.assertEqual(info.date_time, pa.FIXED_ZIP_TIME)
                self.assertEqual(info.create_system, 3)
                self.assertEqual(info.external_attr >> 16, 0o100644)

    def test_output_is_reproducible(self) -> None:
        first = self.package()
        first_digest = first.sha256
        second = self.package()
        self.assertEqual(first_digest, second.sha256)
        self.assertEqual(first.members, second.members)

    def test_map_is_first_member(self) -> None:
        self.package()
        with zipfile.ZipFile(self.output) as archive:
            self.assertEqual(archive.namelist()[0], pa.MAP_MEMBER)
            self.assertTrue(all(name.startswith(pa.SKIN_MEMBER_PREFIX) for name in archive.namelist()[1:]))

    # ---- input validation -------------------------------------------------
    def test_missing_skin_fails(self) -> None:
        (self.skins / "ddz1_back.png").unlink()
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("missing", str(context.exception))
        self.assertFalse(self.output.exists(), "a failed package must not leave an archive")

    def test_extra_skin_fails(self) -> None:
        (self.skins / "ddz1_not_in_manifest.png").write_bytes(png_bytes())
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("not in the manifest", str(context.exception))

    def test_wrong_canvas_fails(self) -> None:
        (self.skins / "ddz1_back.png").write_bytes(png_bytes(256, 128))
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("256x128", str(context.exception))

    def test_not_a_png_fails(self) -> None:
        (self.skins / "ddz1_back.png").write_bytes(b"not a png at all" * 8)
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("PNG signature", str(context.exception))

    def test_truncated_png_fails(self) -> None:
        (self.skins / "ddz1_back.png").write_bytes(png_bytes()[:12])
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("too short", str(context.exception))

    def test_missing_map_fails(self) -> None:
        self.map_path.unlink()
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("generated map not found", str(context.exception))

    def test_empty_map_fails(self) -> None:
        self.map_path.write_bytes(b"")
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("empty", str(context.exception))

    def test_duplicate_manifest_fails(self) -> None:
        self.source.write_text(
            'const char *const s_apButtonLabels[] = {"ready", "ready"};', encoding="utf8"
        )
        with self.assertRaises(pa.PackageError) as context:
            self.package()
        self.assertIn("duplicate", str(context.exception))

    # ---- documentation site copies ---------------------------------------
    def test_pages_public_copies_skins_but_not_the_archive(self) -> None:
        public = self.root / "public"
        result = self.package(pages_public_dir=public)
        skins = public / "skins"
        self.assertEqual(len(list(skins.glob("ddz1_*.png"))), len(manifest_names()))
        self.assertEqual(sorted(path.name for path in skins.glob("ddz1_*.png")), sorted(f"{name}.png" for name in manifest_names()))
        self.assertFalse(
            (public / "downloads" / pa.DOWNLOAD_NAME).exists(),
            "the ZIP belongs to the build and the release, not to the static site",
        )
        self.assertEqual(hashlib.sha256(self.output.read_bytes()).hexdigest(), result.sha256)

    def test_pages_public_publishes_the_cards_under_the_community_base(self) -> None:
        """A client with community skins on takes every skin from `community/`."""
        public = self.root / "public"
        self.package(pages_public_dir=public)
        root = public / "skins"
        community = root / "community"
        expected = {f"{name}.png" for name in manifest_names()}
        self.assertEqual({path.name for path in root.glob("ddz1_*.png")}, expected)
        self.assertEqual({path.name for path in community.glob("ddz1_*.png")}, expected)
        for name in expected:
            self.assertEqual((root / name).read_bytes(), (community / name).read_bytes(), name)
        self.assertFalse((public / "downloads" / pa.DOWNLOAD_NAME).exists())

    def test_pages_public_removes_stale_generated_skin(self) -> None:
        public = self.root / "public"
        skins = public / "skins"
        community = skins / "community"
        skins.mkdir(parents=True)
        community.mkdir(parents=True)
        stale = skins / "ddz1_removed.png"
        stale.write_bytes(png_bytes())
        stale_community = community / "ddz1_removed.png"
        stale_community.write_bytes(png_bytes())
        unrelated = skins / "keep-me.txt"
        unrelated.write_text("not ours", encoding="utf8")
        community_official = community / "official-skin.png"
        community_official.write_bytes(png_bytes())
        # A checkout from before the archive left the site still has this file.
        downloads = public / "downloads"
        downloads.mkdir(parents=True)
        former_archive = downloads / pa.DOWNLOAD_NAME
        former_archive.write_bytes(b"old archive")
        operator_file = downloads / "notes.txt"
        operator_file.write_text("keep me", encoding="utf8")
        self.package(pages_public_dir=public)
        self.assertFalse(stale.exists(), "a skin the manifest no longer lists must not be published")
        self.assertFalse(stale_community.exists(), "the community copy is cleaned the same way")
        self.assertFalse(former_archive.exists(), "the archive must not stay on the site")
        self.assertTrue(unrelated.exists(), "the sync must not delete files outside the game namespace")
        self.assertTrue(community_official.exists(), "official community skins are not ours to delete")
        self.assertTrue(operator_file.exists(), "downloads/ is not ours to empty")

    def test_pages_public_is_idempotent(self) -> None:
        public = self.root / "public"
        first = self.package(pages_public_dir=public)
        archives_after_first = self.output.read_bytes()
        second = self.package(pages_public_dir=public)
        self.assertEqual(first.sha256, second.sha256)
        self.assertEqual(self.output.read_bytes(), archives_after_first)
        self.assertFalse((public / "downloads" / pa.DOWNLOAD_NAME).exists())
        community = public / "skins" / "community"
        self.assertEqual(len(list(community.glob("ddz1_*.png"))), len(manifest_names()))


if __name__ == "__main__":
    unittest.main()
