"""Tests for svg/render_docs_art.py.

The SVG and PNG files that ship with the documentation are checked as they are,
so a broken commit fails here even on a machine without a browser. Everything
that needs a browser is skipped with a stated reason instead of passing quietly:
the render is verified where it can be, and only there.
"""

from __future__ import annotations

import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

try:
    from . import render_docs_art as art
except ImportError:  # pragma: no cover - import style depends on the caller
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import render_docs_art as art

ROOT = pathlib.Path(__file__).resolve().parents[1]
SVG_NS = "{http://www.w3.org/2000/svg}"

# The pages that carry a figure, and the figure each one must reference.
REFERENCES = {
    "README.md": "overview",
    "docs/index.md": "overview",
    "docs/doudizhu/gameplay.md": "room-flow",
    "docs/doudizhu/architecture.md": "projection",
    "docs/doudizhu/ai.md": "bot-decision",
    "docs/doudizhu/quick-start.md": "deployment",
}


def svg_path(name: str) -> pathlib.Path:
    return art.ART_DIR / f"{name}.svg"


def png_path(name: str) -> pathlib.Path:
    return art.IMAGE_DIR / f"{name}.png"


def png_header(path: pathlib.Path) -> tuple[int, int, int]:
    """Width, height and colour type from a PNG's IHDR chunk."""
    payload = path.read_bytes()
    if not payload.startswith(b"\x89PNG\r\n\x1a\n") or payload[12:16] != b"IHDR":
        raise AssertionError(f"{path} is not a PNG with a leading IHDR")
    width, height, _depth, colour, _compression, _filter, _interlace = struct.unpack(">IIBBBBB", payload[16:29])
    return width, height, colour


class SourceTests(unittest.TestCase):
    """The generator itself, without writing anything."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.outliner = art.Outliner(art.FONT_PATH)

    def test_every_diagram_builds_and_passes_the_label_audit(self) -> None:
        svgs = art.build_svgs(self.outliner)
        self.assertEqual(sorted(svgs), sorted(art.DIAGRAMS))

    def test_a_label_that_leaves_the_page_is_rejected(self) -> None:
        art.LABELS.clear()
        self.addCleanup(art.LABELS.clear)
        # Pushed right into the margin, using characters the subset already has.
        art.text(self.outliner, art.WIDTH - 20, 300, "服务端权威", art.BODY, art.INK)
        with self.assertRaises(art.DiagramError) as caught:
            art.audit_labels("probe", self.outliner)
        self.assertIn("服务端权威", str(caught.exception))
        self.assertIn("leaves the page", str(caught.exception))

    def test_two_labels_that_collide_are_rejected(self) -> None:
        art.LABELS.clear()
        self.addCleanup(art.LABELS.clear)
        art.text(self.outliner, 400, 300, "服务端权威", art.BODY, art.INK)
        art.text(self.outliner, 404, 302, "牌局阶段", art.BODY, art.INK)
        with self.assertRaises(art.DiagramError) as caught:
            art.audit_labels("probe", self.outliner)
        self.assertIn("overlap", str(caught.exception))

    def test_two_separated_labels_are_accepted(self) -> None:
        art.LABELS.clear()
        self.addCleanup(art.LABELS.clear)
        art.text(self.outliner, 400, 300, "服务端权威", art.BODY, art.INK)
        art.text(self.outliner, 400, 420, "牌局阶段", art.BODY, art.INK)
        art.audit_labels("probe", self.outliner)

    def test_the_font_subset_covers_every_label(self) -> None:
        # `build_svgs` raises on a missing glyph, so this records the intent:
        # a new label with an absent character must fail, not render as a box.
        art.build_svgs(self.outliner)


class SvgTests(unittest.TestCase):
    """The committed SVG sources."""

    def test_all_five_exist(self) -> None:
        for name in art.DIAGRAMS:
            self.assertTrue(svg_path(name).is_file(), f"{name}.svg is missing")

    def test_canvas_and_viewbox(self) -> None:
        for name in art.DIAGRAMS:
            root = ET.parse(svg_path(name)).getroot()
            self.assertEqual(root.get("width"), str(art.WIDTH), name)
            self.assertEqual(root.get("height"), str(art.HEIGHT), name)
            self.assertEqual(root.get("viewBox"), f"0 0 {art.WIDTH} {art.HEIGHT}", name)

    def test_title_and_description(self) -> None:
        for name in art.DIAGRAMS:
            root = ET.parse(svg_path(name)).getroot()
            title = root.find(f"{SVG_NS}title")
            desc = root.find(f"{SVG_NS}desc")
            self.assertIsNotNone(title, f"{name}.svg has no <title>")
            self.assertIsNotNone(desc, f"{name}.svg has no <desc>")
            self.assertGreater(len(title.text or ""), 0, f"{name}.svg has an empty <title>")
            self.assertGreater(len(desc.text or ""), 0, f"{name}.svg has an empty <desc>")

    def test_no_script_font_or_embedded_image(self) -> None:
        """The picture must not depend on a network, a font file or a raster."""
        for name in art.DIAGRAMS:
            payload = svg_path(name).read_text(encoding="utf-8")
            self.assertNotIn("<script", payload, name)
            self.assertNotIn("@font-face", payload, name)
            self.assertNotIn("<image", payload, name)
            self.assertNotIn("xlink:href", payload, name)

    def test_no_external_references(self) -> None:
        """Only the SVG namespace may appear as a URL."""
        for name in art.DIAGRAMS:
            root = ET.parse(svg_path(name)).getroot()
            for element in root.iter():
                for attribute, value in element.attrib.items():
                    if attribute == "xmlns" or attribute == "{http://www.w3.org/2000/xmlns/}":
                        continue
                    self.assertNotIn("http://", value, f"{name}.svg: {attribute}={value}")
                    self.assertNotIn("https://", value, f"{name}.svg: {attribute}={value}")

    def test_labels_are_outlines_not_text(self) -> None:
        """A committed <text> element would bring the font dependency back."""
        for name in art.DIAGRAMS:
            root = ET.parse(svg_path(name)).getroot()
            self.assertIsNone(root.find(f".//{SVG_NS}text"), f"{name}.svg still uses <text>")


class PngTests(unittest.TestCase):
    """The committed PNGs."""

    def test_signature_size_and_end(self) -> None:
        for name in art.DIAGRAMS:
            path = png_path(name)
            self.assertTrue(path.is_file(), f"{name}.png is missing")
            width, height, colour = png_header(path)
            self.assertEqual((width, height), (art.WIDTH, art.HEIGHT), name)
            self.assertIn(colour, (2, 6), f"{name}.png is neither RGB nor RGBA")
            self.assertTrue(path.read_bytes().endswith(b"IEND\xaeB`\x82"), f"{name}.png has no IEND")

    def test_the_decoder_accepts_what_the_browser_wrote(self) -> None:
        for name in art.DIAGRAMS:
            width, height, channels, pixels = art.read_png(png_path(name))
            self.assertEqual((width, height), (art.WIDTH, art.HEIGHT), name)
            self.assertIn(channels, (3, 4), name)
            self.assertEqual(len(pixels), width * height * channels, name)

    def test_identical_files_do_not_differ(self) -> None:
        self.assertEqual(art.differing_share(png_path("overview"), png_path("overview")), 0.0)

    def test_a_different_figure_differs(self) -> None:
        share = art.differing_share(png_path("overview"), png_path("room-flow"))
        self.assertGreater(share, art.PIXEL_DIFF_LIMIT)


class ReferenceTests(unittest.TestCase):
    """Every figure is used, and every use points at a file that exists."""

    def test_pages_reference_their_figure(self) -> None:
        for relative, name in REFERENCES.items():
            page = ROOT / relative
            self.assertTrue(page.is_file(), f"{relative} is missing")
            payload = page.read_text(encoding="utf-8")
            self.assertIn(f"images/{name}.png", payload, f"{relative} does not show {name}.png")

    def test_every_figure_is_referenced_somewhere(self) -> None:
        used = set(REFERENCES.values())
        self.assertEqual(used, set(art.DIAGRAMS), "a figure is generated but never shown")

    def test_referenced_files_exist(self) -> None:
        for name in art.DIAGRAMS:
            self.assertTrue(png_path(name).is_file(), f"{name}.png is referenced but missing")


def available_browser() -> str | None:
    """The browser this machine can render with, or None."""
    try:
        return art.find_browser(None)
    except art.DiagramError:
        return None


class CheckModeTests(unittest.TestCase):
    """`--check` must fail on a stale or damaged PNG, not just report."""

    def run_check(self, art_dir: pathlib.Path, image_dir: pathlib.Path) -> subprocess.CompletedProcess[str]:
        command = [
            sys.executable,
            str(ROOT / "svg" / "render_docs_art.py"),
            "--check",
            "--art-dir",
            str(art_dir),
            "--image-dir",
            str(image_dir),
        ]
        browser = available_browser()
        if browser:
            command += ["--browser", browser]
        return subprocess.run(command, capture_output=True, text=True, check=False)

    def test_check_accepts_the_committed_files(self) -> None:
        if available_browser() is None:
            self.skipTest("no Chromium-based browser on this machine, so the render cannot be rechecked here")
        result = self.run_check(art.ART_DIR, art.IMAGE_DIR)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_check_rejects_a_missing_png(self) -> None:
        if available_browser() is None:
            self.skipTest("no Chromium-based browser on this machine, so `--check` cannot run")
        with tempfile.TemporaryDirectory(prefix="ddz-art-test-") as workspace:
            images = pathlib.Path(workspace) / "images"
            images.mkdir()
            for name in art.DIAGRAMS:
                if name != "overview":
                    shutil.copy2(png_path(name), images / f"{name}.png")
            result = self.run_check(art.ART_DIR, images)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("overview", result.stdout + result.stderr)

    def test_check_rejects_a_damaged_png(self) -> None:
        if available_browser() is None:
            self.skipTest("no Chromium-based browser on this machine, so `--check` cannot run")
        with tempfile.TemporaryDirectory(prefix="ddz-art-test-") as workspace:
            images = pathlib.Path(workspace) / "images"
            images.mkdir()
            for name in art.DIAGRAMS:
                payload = png_path(name).read_bytes()
                if name == "projection":
                    # Same size, different pixels: only a real comparison catches this.
                    mutated = bytearray(payload)
                    mutated[-40:-4] = bytes((byte ^ 0xFF) for byte in mutated[-40:-4])
                    payload = bytes(mutated)
                (images / f"{name}.png").write_bytes(payload)
            result = self.run_check(art.ART_DIR, images)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)


class CommittedCheckTests(unittest.TestCase):
    """`--check-committed`: the browser-free check the documentation build runs."""

    def run_committed_check(
        self,
        art_dir: pathlib.Path,
        image_dir: pathlib.Path,
        *extra: str,
    ) -> subprocess.CompletedProcess[str]:
        # `-S` keeps site-packages off the path, so this fails if the check ever
        # grows a dependency on fontTools or anything else installed separately.
        command = [
            sys.executable,
            "-S",
            str(ROOT / "svg" / "render_docs_art.py"),
            "--check-committed",
            "--art-dir",
            str(art_dir),
            "--image-dir",
            str(image_dir),
            *extra,
        ]
        return subprocess.run(command, capture_output=True, text=True, check=False)

    def test_accepts_the_committed_files_without_site_packages(self) -> None:
        result = self.run_committed_check(art.ART_DIR, art.IMAGE_DIR)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rejects_a_missing_png(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ddz-art-committed-") as workspace:
            images = pathlib.Path(workspace) / "images"
            images.mkdir()
            for name in art.DIAGRAMS:
                if name != "overview":
                    shutil.copy2(png_path(name), images / f"{name}.png")
            result = self.run_committed_check(art.ART_DIR, images)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("overview.png: missing", result.stdout + result.stderr)

    def test_rejects_a_damaged_png(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ddz-art-committed-") as workspace:
            images = pathlib.Path(workspace) / "images"
            images.mkdir()
            for name in art.DIAGRAMS:
                payload = png_path(name).read_bytes()
                if name == "projection":
                    # Same size, same header, broken pixel stream and checksum.
                    mutated = bytearray(payload)
                    mutated[-40:-4] = bytes((byte ^ 0xFF) for byte in mutated[-40:-4])
                    payload = bytes(mutated)
                (images / f"{name}.png").write_bytes(payload)
            result = self.run_committed_check(art.ART_DIR, images)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("projection.png", result.stdout + result.stderr)

    def test_rejects_an_svg_with_the_wrong_canvas(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ddz-art-committed-") as workspace:
            sources = pathlib.Path(workspace) / "art"
            sources.mkdir()
            for name in art.DIAGRAMS:
                payload = svg_path(name).read_text(encoding="utf-8")
                if name == "bot-decision":
                    payload = payload.replace('width="1440"', 'width="1000"', 1)
                (sources / f"{name}.svg").write_text(payload, encoding="utf-8")
            result = self.run_committed_check(sources, art.IMAGE_DIR)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("bot-decision.svg", result.stdout + result.stderr)


class SvgSourceCheckTests(unittest.TestCase):
    """`--check-svg`: the cheap gate that keeps a README edit out of the browser."""

    def run_source_check(self, art_dir: pathlib.Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(ROOT / "svg" / "render_docs_art.py"), "--check-svg", "--art-dir", str(art_dir)],
            capture_output=True,
            text=True,
            check=False,
        )

    def require_font_tools(self) -> None:
        if not art.HAVE_FONTTOOLS:
            self.skipTest("fontTools is not installed, so the generator cannot build an SVG to compare")

    def test_accepts_the_committed_svg(self) -> None:
        self.require_font_tools()
        result = self.run_source_check(art.ART_DIR)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SVG sources match the generator", result.stdout)

    def test_rejects_a_stale_svg(self) -> None:
        self.require_font_tools()
        with tempfile.TemporaryDirectory(prefix="ddz-art-sources-") as workspace:
            sources = pathlib.Path(workspace) / "art"
            sources.mkdir()
            for name in art.DIAGRAMS:
                payload = svg_path(name).read_text(encoding="utf-8")
                if name == "room-flow":
                    # Still valid SVG, but not what the generator writes.
                    payload = payload.replace("</svg>", "<desc>hand edited</desc></svg>", 1)
                (sources / f"{name}.svg").write_text(payload, encoding="utf-8")
            result = self.run_source_check(sources)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("room-flow", result.stdout + result.stderr)


class DecoderTests(unittest.TestCase):
    """The hand written PNG reader, checked against a file it did not write."""

    def test_decodes_a_known_image(self) -> None:
        # A 2x2 RGB image made by hand: one solid colour, one gradient row.
        width, height = 2, 2
        rows = [
            bytes((10, 20, 30, 40, 50, 60)),
            bytes((70, 80, 90, 100, 110, 120)),
        ]
        raw = b"".join(b"\x00" + row for row in rows)
        import zlib

        def chunk(kind: bytes, body: bytes) -> bytes:
            return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

        payload = (
            b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b"")
        )
        with tempfile.TemporaryDirectory(prefix="ddz-art-png-") as workspace:
            path = pathlib.Path(workspace) / "probe.png"
            path.write_bytes(payload)
            got_width, got_height, channels, pixels = art.read_png(path)
        self.assertEqual((got_width, got_height, channels), (width, height, 3))
        self.assertEqual(pixels, rows[0] + rows[1])

    def test_rejects_a_truncated_file(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ddz-art-png-") as workspace:
            path = pathlib.Path(workspace) / "broken.png"
            path.write_bytes(png_path("overview").read_bytes()[:1024])
            with self.assertRaises(art.DiagramError):
                art.read_png(path)


if __name__ == "__main__":
    unittest.main()
