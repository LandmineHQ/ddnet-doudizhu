"""Tests for the official skin mirror.

The tests run a local HTTP server that speaks the same catalog format as the
official DDNet database, so no test touches the network. Each test drives the
real `sync()` function and inspects the resulting site tree.
"""

from __future__ import annotations

import http.server
import json
import hashlib
import shutil
import struct
import sys
import tempfile
import threading
import unittest
import urllib.parse
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import sync_official_skins as mirror


def make_png(width: int = 2, height: int = 2, colour: tuple[int, int, int] = (255, 0, 0)) -> bytes:
    """A minimal but complete RGBA PNG, valid enough for the verifier."""

    def chunk(kind: bytes, payload: bytes) -> bytes:
        body = kind + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + bytes(colour) + b"\xff" * (width - 1) + b"\xff" * 0 for _ in range(height))
    # One filter byte plus width RGBA pixels per row.
    raw = b"".join(b"\x00" + bytes(colour) * width for _ in range(height))
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


class CatalogServer:
    """Serves `/skins.json` plus one PNG per (type, name, uhd) it is given."""

    def __init__(self) -> None:
        self.catalog: dict = {"version": "test", "skins": []}
        self.images: dict[str, bytes] = {}
        self.requests: list[str] = []
        self.fail_paths: dict[str, int] = {}
        self.lock = threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802 - http.server API
                # The client percent-encodes spaces; the real server resolves the
                # decoded path, so the fixture has to do the same.
                path = urllib.parse.unquote(self.path)
                with outer.lock:
                    outer.requests.append(path)
                if path in outer.fail_paths:
                    self.send_error(outer.fail_paths[path])
                    return
                if path == "/skins.json":
                    payload = json.dumps(outer.catalog).encode()
                else:
                    payload = outer.images.get(path)
                if payload is None:
                    self.send_error(404)
                    return
                etag = '"' + hashlib.sha256(payload).hexdigest() + '"'
                if self.headers.get("If-None-Match") == etag:
                    self.send_response(304)  # noqa: the fixture mimics the real server
                    self.send_header("ETag", etag)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("ETag", etag)
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *args) -> None:
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def base(self) -> str:
        host, port = self.httpd.server_address[:2]
        return f"http://{host}:{port}/"

    def add(self, name: str, skin_type: str = "normal", uhd: bool = False, creator: str = "someone", license: str = "CC0") -> None:
        self.catalog["skins"].append(
            {
                "name": name,
                "type": skin_type,
                "hd": {"uhd": uhd},
                "creator": creator,
                "license": license,
                "bodypart": "full",
                "gameversion": "tw-0.6",
                "date": "2020-01-01",
                "skinpack": "",
                "imgtype": "png",
            }
        )
        prefix = "community/" if skin_type == "community" else ""
        self.images[f"/{prefix}{name}.png"] = make_png(colour=(len(self.images) + 1, 10, 20))
        if uhd:
            self.images[f"/{prefix}uhd/{name}.png"] = make_png(width=4, height=4, colour=(30, 40, 50))

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


class MirrorTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="ddz-mirror-"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.public = self.root / "public"
        self.mirror = self.root / "mirror"
        self.public.mkdir()
        self.server = CatalogServer()
        self.addCleanup(self.server.close)

    def sync(self, **kwargs) -> mirror.SyncResult:
        return mirror.sync(
            mirror_dir=self.mirror,
            pages_public_dir=self.public,
            source_base=self.server.base,
            allow_http=True,
            workers=4,
            log=lambda message: None,
            **kwargs,
        )

    def image(self, relative: str) -> bytes:
        return (self.public / "skins" / relative).read_bytes()


class InitialSync(MirrorTestCase):
    def test_writes_normal_community_and_uhd(self) -> None:
        self.server.add("plain")
        self.server.add("Fancy Cat", uhd=True)
        self.server.add("Holiday", skin_type="community", uhd=True)

        result = self.sync()

        self.assertTrue(self.image("plain.png"))
        self.assertTrue(self.image("Fancy Cat.png"))
        self.assertTrue(self.image("uhd/Fancy Cat.png"))
        self.assertTrue(self.image("community/Holiday.png"))
        self.assertTrue(self.image("community/uhd/Holiday.png"))
        # Every official entry is also published into the other skin root.
        self.assertEqual(self.image("community/plain.png"), self.image("plain.png"))
        self.assertEqual(self.image("community/Fancy Cat.png"), self.image("Fancy Cat.png"))
        self.assertEqual(self.image("community/uhd/Fancy Cat.png"), self.image("uhd/Fancy Cat.png"))
        self.assertEqual(self.image("Holiday.png"), self.image("community/Holiday.png"))
        self.assertEqual(self.image("uhd/Holiday.png"), self.image("community/uhd/Holiday.png"))
        self.assertEqual(len(result.added), 10)
        self.assertTrue(result.changed)
        manifest = json.loads((self.mirror / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema_version"], mirror.SCHEMA_VERSION)
        self.assertEqual(len(manifest["skins"]), 3)
        types = {item["type"] for item in manifest["skins"]}
        self.assertEqual(types, {"normal", "community"})
        record = next(item for item in manifest["skins"] if item["name"] == "Fancy Cat")
        self.assertEqual(record["standard"]["path"], "Fancy Cat.png")
        self.assertEqual(record["uhd"]["path"], "uhd/Fancy Cat.png")
        self.assertEqual(record["license"], "CC0")
        community = next(item for item in manifest["skins"] if item["name"] == "Holiday")
        self.assertEqual(community["standard"]["path"], "community/Holiday.png")
        self.assertEqual(community["standard"]["url"], self.server.base + "community/Holiday.png")
        self.assertEqual(community["uhd"]["path"], "community/uhd/Holiday.png")

    def test_community_images_are_requested_from_the_community_prefix(self) -> None:
        self.server.add("plain")
        self.server.add("Holiday", skin_type="community", uhd=True)

        self.sync()

        community_requests = [path for path in self.server.requests if "/community/" in path]
        self.assertTrue(community_requests)
        self.assertTrue(any(path.endswith("/community/Holiday.png") for path in community_requests))
        self.assertTrue(any(path.endswith("/community/uhd/Holiday.png") for path in community_requests))
        # Cross-category copies come from local verified primary bytes, not extra requests.
        self.assertNotIn("/community/plain.png", self.server.requests)
        self.assertNotIn("/Holiday.png", self.server.requests)
        self.assertNotIn("/uhd/Holiday.png", self.server.requests)

    def test_only_community_catalog_is_mirrored(self) -> None:
        self.server.add("Holiday", skin_type="community")
        self.sync()
        self.assertTrue(self.image("community/Holiday.png"))
        self.assertEqual(self.image("Holiday.png"), self.image("community/Holiday.png"))

    def test_same_name_in_both_categories_keeps_two_files(self) -> None:
        self.server.add("Shared")
        self.server.add("Shared", skin_type="community")

        result = self.sync()

        self.assertTrue(self.image("Shared.png"))
        self.assertTrue(self.image("community/Shared.png"))
        self.assertNotEqual(self.image("Shared.png"), self.image("community/Shared.png"))
        self.assertEqual(len(result.added), 2)
        manifest = json.loads((self.mirror / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(len(manifest["skins"]), 2)
        mirror.check_mirror(self.public, self.mirror)

    def test_case_only_same_name_across_categories_keeps_both_without_collision(self) -> None:
        self.server.add("Shared", uhd=True)
        self.server.add("shared", skin_type="community")

        result = self.sync()

        self.assertEqual(len(result.added), 3)
        self.assertTrue(self.image("Shared.png"))
        self.assertTrue(self.image("uhd/Shared.png"))
        self.assertTrue(self.image("community/shared.png"))
        self.assertNotEqual(self.image("Shared.png"), self.image("community/shared.png"))
        # Neither category mirrors into the other when the casefolded name collides.
        # Compare exact directory entry names: `Path.exists()` is case-insensitive
        # on Windows, so `community/Shared.png` would otherwise resolve to `shared.png`.
        community_names = {path.name for path in (self.public / "skins" / "community").iterdir()}
        self.assertEqual(community_names, {"shared.png"})
        self.assertFalse((self.public / "skins" / "community" / "uhd").exists())
        uhd_names = {path.name for path in (self.public / "skins" / "uhd").iterdir()}
        self.assertEqual(uhd_names, {"Shared.png"})
        root_names = {path.name for path in (self.public / "skins").iterdir()}
        self.assertNotIn("shared.png", root_names)
        mirror.check_mirror(self.public, self.mirror)

    def test_manifest_keeps_catalog_metadata_verbatim(self) -> None:
        self.server.add("Mystery", creator="", license="unknown")
        self.sync()
        manifest = json.loads((self.mirror / "manifest.json").read_text(encoding="utf-8"))
        record = manifest["skins"][0]
        self.assertEqual(record["license"], "unknown")
        self.assertEqual(record["creator"], "")
        licenses = (self.mirror / "LICENSES.md").read_text(encoding="utf-8")
        self.assertIn("unknown", licenses)
        self.assertIn("not a", licenses)

    def test_source_catalog_is_archived(self) -> None:
        self.server.add("plain")
        self.sync()
        archived = json.loads((self.mirror / "source-skins.json").read_text(encoding="utf-8"))
        self.assertEqual(archived["version"], "test")
        manifest = json.loads((self.mirror / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(len(manifest["catalog_sha256"]), 64)


class RepeatedSync(MirrorTestCase):
    def test_second_run_downloads_nothing(self) -> None:
        self.server.add("plain")
        self.server.add("other")
        self.server.add("community one", skin_type="community", uhd=True)
        self.sync()
        first_bytes = self.image("plain.png")
        community_bytes = self.image("community/community one.png")
        self.server.requests.clear()

        result = self.sync()

        # Every image is still revalidated (that is how a replaced upstream image
        # is noticed) but a 304 must not download the body again.
        self.assertFalse(result.changed)
        self.assertEqual(result.added, [])
        self.assertEqual(result.updated, [])
        self.assertEqual(result.removed, [])
        self.assertEqual(result.downloaded_bytes, 0)
        self.assertEqual(self.image("plain.png"), first_bytes)
        self.assertEqual(self.image("community/plain.png"), first_bytes)
        self.assertEqual(self.image("community/community one.png"), community_bytes)
        self.assertEqual(self.image("community one.png"), community_bytes)
        self.assertEqual(self.image("uhd/community one.png"), self.image("community/uhd/community one.png"))

    def test_missing_community_copy_is_restored(self) -> None:
        self.server.add("Holiday", skin_type="community", uhd=True)
        self.sync()
        (self.public / "skins" / "community" / "Holiday.png").unlink()
        (self.public / "skins" / "community" / "uhd" / "Holiday.png").unlink()
        result = self.sync()
        self.assertEqual(sorted(result.added), ["community/Holiday.png", "community/uhd/Holiday.png"])
        self.assertTrue(self.image("community/Holiday.png"))
        self.assertTrue(self.image("community/uhd/Holiday.png"))

    def test_changed_upstream_image_is_replaced(self) -> None:
        self.server.add("plain")
        self.sync()
        self.server.images["/plain.png"] = make_png(colour=(1, 2, 3))
        result = self.sync()
        self.assertEqual(sorted(result.updated), ["community/plain.png", "plain.png"])
        self.assertEqual(self.image("plain.png"), self.server.images["/plain.png"])
        self.assertEqual(self.image("community/plain.png"), self.server.images["/plain.png"])

    def test_missing_local_copy_is_redownloaded(self) -> None:
        self.server.add("plain")
        self.sync()
        (self.public / "skins" / "plain.png").unlink()
        result = self.sync()
        self.assertEqual(result.added, ["plain.png"])
        self.assertTrue(self.image("plain.png"))

    def test_missing_cross_category_copy_is_restored_without_redownload(self) -> None:
        self.server.add("china", uhd=True)
        self.server.add("Holiday", skin_type="community", uhd=True)
        self.sync()
        self.server.requests.clear()
        (self.public / "skins" / "community" / "china.png").unlink()
        (self.public / "skins" / "community" / "uhd" / "china.png").unlink()
        (self.public / "skins" / "Holiday.png").unlink()
        (self.public / "skins" / "uhd" / "Holiday.png").unlink()

        result = self.sync()

        self.assertEqual(result.downloaded_bytes, 0)
        self.assertEqual(sorted(result.added), ["Holiday.png", "community/china.png", "community/uhd/china.png", "uhd/Holiday.png"])
        self.assertEqual(self.image("community/china.png"), self.image("china.png"))
        self.assertEqual(self.image("community/uhd/china.png"), self.image("uhd/china.png"))
        self.assertEqual(self.image("Holiday.png"), self.image("community/Holiday.png"))
        self.assertEqual(self.image("uhd/Holiday.png"), self.image("community/uhd/Holiday.png"))
        mirror.check_mirror(self.public, self.mirror)

    def test_modified_cross_category_copy_is_repaired_without_redownload(self) -> None:
        self.server.add("china")
        self.sync()
        (self.public / "skins" / "community" / "china.png").write_bytes(make_png(colour=(9, 9, 9)))

        result = self.sync()

        self.assertEqual(result.downloaded_bytes, 0)
        self.assertEqual(result.updated, ["community/china.png"])
        self.assertEqual(self.image("community/china.png"), self.image("china.png"))
        mirror.check_mirror(self.public, self.mirror)

    def test_removing_shared_community_entry_promotes_normal_copy_into_community(self) -> None:
        self.server.add("Shared")
        self.server.add("Shared", skin_type="community", uhd=True)
        self.sync()
        self.assertNotEqual(self.image("Shared.png"), self.image("community/Shared.png"))

        self.server.catalog["skins"] = [
            entry
            for entry in self.server.catalog["skins"]
            if not (entry["name"] == "Shared" and entry["type"] == "community")
        ]
        result = self.sync()

        self.assertEqual(result.updated, ["community/Shared.png"])
        self.assertEqual(result.removed, ["community/uhd/Shared.png"])
        self.assertEqual(self.image("community/Shared.png"), self.image("Shared.png"))
        self.assertFalse((self.public / "skins" / "community" / "uhd" / "Shared.png").exists())
        mirror.check_mirror(self.public, self.mirror)

    def test_adding_same_name_community_entry_replaces_normal_mirror_copy(self) -> None:
        self.server.add("Shared")
        self.sync()
        self.assertEqual(self.image("community/Shared.png"), self.image("Shared.png"))

        self.server.add("Shared", skin_type="community")
        result = self.sync()

        self.assertEqual(result.added, ["community/Shared.png"])
        self.assertEqual(result.updated, [])
        self.assertNotEqual(self.image("community/Shared.png"), self.image("Shared.png"))
        self.assertEqual(self.image("community/Shared.png"), self.server.images["/community/Shared.png"])
        mirror.check_mirror(self.public, self.mirror)


class ScopeProtection(MirrorTestCase):
    def test_card_art_and_unknown_files_survive(self) -> None:
        (self.public / "skins").mkdir(parents=True)
        (self.public / "skins" / "ddz1_back.png").write_bytes(make_png())
        (self.public / "skins" / "notes.txt").write_text("hand written", encoding="utf-8")
        self.server.add("plain")
        self.server.add("Holiday", skin_type="community")
        self.sync()
        self.assertTrue((self.public / "skins" / "ddz1_back.png").is_file())
        self.assertTrue((self.public / "skins" / "notes.txt").is_file())
        self.assertTrue((self.public / "skins" / "community" / "Holiday.png").is_file())

    def test_removed_community_entry_deletes_only_its_image(self) -> None:
        self.server.add("keep")
        self.server.add("Holiday", skin_type="community", uhd=True)
        self.sync()
        community_file = self.public / "skins" / "community" / "Holiday.png"
        community_uhd = self.public / "skins" / "community" / "uhd" / "Holiday.png"
        normal_file = self.public / "skins" / "Holiday.png"
        normal_uhd = self.public / "skins" / "uhd" / "Holiday.png"
        self.assertTrue(community_file.is_file())
        self.assertTrue(normal_file.is_file())
        self.server.catalog["skins"] = [entry for entry in self.server.catalog["skins"] if entry["name"] != "Holiday"]
        result = self.sync()
        self.assertEqual(
            sorted(result.removed),
            ["Holiday.png", "community/Holiday.png", "community/uhd/Holiday.png", "uhd/Holiday.png"],
        )
        self.assertFalse(community_file.exists())
        self.assertFalse(community_uhd.exists())
        self.assertFalse(normal_file.exists())
        self.assertFalse(normal_uhd.exists())
        self.assertTrue(self.image("keep.png"))
        self.assertEqual(self.image("community/keep.png"), self.image("keep.png"))

    def test_removed_catalog_entry_deletes_only_its_image(self) -> None:
        self.server.add("keep")
        self.server.add("drop")
        self.sync()
        (self.public / "skins" / "ddz1_back.png").write_bytes(make_png())
        (self.public / "skins" / "community" / "ddz1_back.png").write_bytes(make_png())
        self.server.catalog["skins"] = [entry for entry in self.server.catalog["skins"] if entry["name"] != "drop"]
        result = self.sync()
        self.assertEqual(result.removed, ["community/drop.png", "drop.png"])
        self.assertFalse((self.public / "skins" / "drop.png").exists())
        self.assertFalse((self.public / "skins" / "community" / "drop.png").exists())
        self.assertTrue(self.image("keep.png"))
        self.assertEqual(self.image("community/keep.png"), self.image("keep.png"))
        self.assertTrue((self.public / "skins" / "ddz1_back.png").is_file())
        self.assertTrue((self.public / "skins" / "community" / "ddz1_back.png").is_file())


class FailureKeepsPreviousMirror(MirrorTestCase):
    def test_download_failure_leaves_tree_untouched(self) -> None:
        self.server.add("stable")
        self.sync()
        before = self.image("stable.png")
        manifest_before = (self.mirror / "manifest.json").read_bytes()

        self.server.add("broken")
        self.server.fail_paths["/broken.png"] = 500
        with self.assertRaises(mirror.SyncError):
            self.sync()

        self.assertEqual(self.image("stable.png"), before)
        self.assertFalse((self.public / "skins" / "broken.png").exists())
        self.assertEqual((self.mirror / "manifest.json").read_bytes(), manifest_before)

    def test_invalid_community_png_is_rejected_before_publish(self) -> None:
        self.server.add("stable")
        self.sync()
        before = self.image("stable.png")
        self.server.add("Holiday", skin_type="community")
        self.server.images["/community/Holiday.png"] = b"not a png at all"
        with self.assertRaises(mirror.SyncError):
            self.sync()
        self.assertFalse((self.public / "skins" / "community" / "Holiday.png").exists())
        self.assertEqual(self.image("stable.png"), before)

    def test_invalid_png_is_rejected_before_publish(self) -> None:
        self.server.add("stable")
        self.sync()
        before = self.image("stable.png")
        self.server.add("corrupt")
        self.server.images["/corrupt.png"] = b"not a png at all"
        with self.assertRaises(mirror.SyncError):
            self.sync()
        self.assertFalse((self.public / "skins" / "corrupt.png").exists())
        self.assertEqual(self.image("stable.png"), before)

    def test_truncated_png_is_rejected(self) -> None:
        self.server.add("stable")
        self.sync()
        self.server.add("cut")
        self.server.images["/cut.png"] = make_png()[:30]
        with self.assertRaises(mirror.SyncError):
            self.sync()
        self.assertFalse((self.public / "skins" / "cut.png").exists())


class CatalogValidation(MirrorTestCase):
    def test_rejects_path_traversal(self) -> None:
        self.server.add("../../escape")
        with self.assertRaises(mirror.SyncError):
            self.sync()
        self.assertFalse((self.root / "escape.png").exists())
        self.assertFalse((self.public / "escape.png").exists())

    def test_rejects_card_art_namespace(self) -> None:
        self.server.add("ddz1_back")
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_case_only_collision(self) -> None:
        self.server.add("Tee")
        self.server.add("tee")
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_case_only_collision_in_community(self) -> None:
        self.server.add("Tee", skin_type="community")
        self.server.add("tee", skin_type="community")
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_duplicate_entry(self) -> None:
        self.server.add("plain")
        self.server.add("plain")
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_non_png_image_type(self) -> None:
        self.server.add("plain")
        self.server.catalog["skins"][0]["imgtype"] = "svg"
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_missing_uhd_flag(self) -> None:
        self.server.add("plain")
        self.server.catalog["skins"][0]["hd"] = {}
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_unsupported_skin_type(self) -> None:
        self.server.add("plain")
        self.server.catalog["skins"][0]["type"] = "template"
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_rejects_empty_catalog(self) -> None:
        with self.assertRaises(mirror.SyncError):
            self.sync()

    def test_plain_http_is_refused_without_flag(self) -> None:
        self.server.add("plain")
        with self.assertRaises(mirror.SyncError):
            mirror.sync(
                mirror_dir=self.mirror,
                pages_public_dir=self.public,
                source_base=self.server.base,
                allow_http=False,
                workers=2,
                log=lambda message: None,
            )


class CheckMirror(MirrorTestCase):
    def test_detects_missing_and_modified_files(self) -> None:
        self.server.add("plain")
        self.server.add("other", uhd=True)
        self.sync()
        mirror.check_mirror(self.public, self.mirror)

        (self.public / "skins" / "plain.png").unlink()
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

        (self.public / "skins" / "other.png").write_bytes(make_png(colour=(9, 9, 9)))
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

    def test_reports_image_count(self) -> None:
        self.server.add("a", uhd=True)
        self.server.add("b", skin_type="community")
        self.sync()
        # Captured stdout is not needed: reaching here without an exception is
        # the contract, the count is reported for humans.
        mirror.check_mirror(self.public, self.mirror)

    def test_rejects_manifest_with_unknown_type(self) -> None:
        self.server.add("plain")
        self.sync()
        path = self.mirror / "manifest.json"
        manifest = json.loads(path.read_text(encoding="utf-8"))
        manifest["skins"][0]["type"] = "template"
        path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

    def test_detects_missing_and_modified_cross_category_copies(self) -> None:
        self.server.add("china", uhd=True)
        self.server.add("Holiday", skin_type="community")
        self.sync()
        mirror.check_mirror(self.public, self.mirror)

        (self.public / "skins" / "community" / "china.png").unlink()
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

        self.sync()
        (self.public / "skins" / "community" / "china.png").write_bytes(make_png(colour=(8, 8, 8)))
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

        self.sync()
        (self.public / "skins" / "community" / "uhd" / "china.png").unlink()
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

        self.sync()
        (self.public / "skins" / "Holiday.png").unlink()
        with self.assertRaises(mirror.SyncError):
            mirror.check_mirror(self.public, self.mirror)

    def test_materialize_local_mirrors_populates_copies_offline(self) -> None:
        self.server.add("china", uhd=True)
        self.server.add("Holiday", skin_type="community")
        self.sync()
        self.server.close()  # any network request from here on would fail
        (self.public / "skins" / "community" / "china.png").unlink()
        (self.public / "skins" / "community" / "uhd" / "china.png").unlink()
        (self.public / "skins" / "Holiday.png").unlink()

        result = mirror.materialize_local_mirrors(self.public, self.mirror, log=lambda message: None)

        self.assertEqual(sorted(result.added), ["Holiday.png", "community/china.png", "community/uhd/china.png"])
        self.assertEqual(result.updated, [])
        self.assertEqual(result.unchanged, [])
        self.assertEqual(self.image("community/china.png"), self.image("china.png"))
        self.assertEqual(self.image("community/uhd/china.png"), self.image("uhd/china.png"))
        self.assertEqual(self.image("Holiday.png"), self.image("community/Holiday.png"))
        mirror.check_mirror(self.public, self.mirror)
        licenses = (self.mirror / "LICENSES.md").read_text(encoding="utf-8")
        self.assertIn("published across skins/ and skins/community/", licenses)

        (self.public / "skins" / "china.png").unlink()
        with self.assertRaises(mirror.SyncError):
            mirror.materialize_local_mirrors(self.public, self.mirror, log=lambda message: None)


if __name__ == "__main__":
    unittest.main()
