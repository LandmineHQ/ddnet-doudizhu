"""Check the embedded sound set against the manifest, the map and the files.

Three things have to agree for a cue to reach a client:

* `src/game/server/doudizhu/sound.h` names the sounds and their indices, because
  the controller sends an index in a `Sv_MapSoundGlobal` message.
* `tools/doudizhu/make_map.py` writes one `MAPITEMTYPE_SOUND` item per index, in
  the same order, because the client resolves the index through that list.
* `data/sounds/doudizhu/<name>.opus` is what the map embeds, and the client only
  accepts an Ogg Opus stream that libopusfile can open.

This module checks all three against each other, and decodes every file again
when the bundled opus decoder is available, so a broken render fails here rather
than in a running client.

Usage:
    python -m unittest tools.doudizhu.test_audio
    python tools/doudizhu/test_audio.py
"""

from __future__ import annotations

import ctypes
import pathlib
import re
import sys
import unittest

TOP = pathlib.Path(__file__).resolve().parents[2]
SOUND_HEADER = TOP / "src" / "game" / "server" / "doudizhu" / "sound.h"
SOUND_DIR = TOP / "data" / "sounds" / "doudizhu"
OPUSFILE = TOP / "ddnet-libs" / "opus" / "windows" / "lib64" / "libopusfile.dll"

sys.path.insert(0, str(TOP / "tools" / "doudizhu"))
import make_map  # noqa: E402

# The three loops: the map places them as room sources and the client loops them.
BACKGROUND_TRACKS = {
	"bgm_calm",
	"bgm_lobby",
	"bgm_table",
	"bgm_calm_midi",
	"bgm_lobby_midi",
	"bgm_table_midi",
}

# A generous ceiling: the current set is about 1.13 MB with the six loops, and the
# map is the only carrier, so the number is what keeps the total download in check.
MAX_TOTAL_BYTES = 1400 * 1024


def header_entries() -> list[tuple[int, str]]:
    """The `NAME = <int>` entries of the `ESound` enum, in declaration order."""
    text = SOUND_HEADER.read_text(encoding="utf-8")
    start = text.index("enum class ESound : int")
    end = text.index("};", start)
    body = text[start:end]
    entries: list[tuple[int, str]] = []
    expected = 0
    # The names contain digits (`BID_1`..`BID_3`), so the character class has to
    # include them; a class of letters only silently skips those three entries.
    name_pattern = r"[A-Z][A-Z0-9_]*"
    for line in body.splitlines():
        match = re.match(rf"\s*({name_pattern})\s*=\s*(\d+)\s*,", line)
        if match is None:
            match = re.match(rf"\s*({name_pattern})\s*,", line)
            if match is None:
                continue
            name = match.group(1)
            if name == "COUNT":
                continue
            entries.append((expected, name))
            expected += 1
            continue
        name = match.group(1)
        if name == "COUNT":
            continue
        index = int(match.group(2))
        entries.append((index, name))
        expected = index + 1
    return entries


def sound_names_from_header() -> list[str]:
    """The names in `SoundName`, which is the string the map embeds."""
    text = SOUND_HEADER.read_text(encoding="utf-8")
    start = text.index("inline constexpr const char *SoundName")
    end = text.index("\n}\n", start)
    body = text[start:end]
    names: dict[str, str] = {}
    # `bid_1`..`bid_3` carry a digit, so the file name class has to allow one.
    for match in re.finditer(r'case ESound::([A-Z][A-Z0-9_]*):\s*return "([a-z][a-z0-9_]*)";', body):
        names[match.group(1)] = match.group(2)
    return [names[enum_name] for _, enum_name in header_entries() if enum_name in names]


def ogg_comment_strings(blob: bytes) -> list[str]:
    """The `OpusTags` comment list of a stream, read from the second page."""
    position = 0
    pages: list[tuple[int, bytes]] = []
    while position + 27 <= len(blob) and len(pages) < 3:
        if blob[position : position + 4] != b"OggS":
            raise ValueError("missing OggS capture pattern")
        lacing = blob[position + 26]
        header_size = 27 + lacing
        body_size = sum(blob[position + 27 + index] for index in range(lacing))
        pages.append((position, blob[position + header_size : position + header_size + body_size]))
        position += header_size + body_size
    if len(pages) < 2:
        raise ValueError("stream has no tags page")
    body = pages[1][1]
    if not body.startswith(b"OpusTags"):
        raise ValueError("second page is not OpusTags")
    offset = 8
    vendor_size = int.from_bytes(body[offset : offset + 4], "little")
    offset += 4 + vendor_size
    count = int.from_bytes(body[offset : offset + 4], "little")
    offset += 4
    comments = []
    for _ in range(count):
        size = int.from_bytes(body[offset : offset + 4], "little")
        offset += 4
        comments.append(body[offset : offset + size].decode("utf-8", "replace"))
        offset += size
    return comments


class AudioSetTest(unittest.TestCase):
    """The manifest, the files on disk and the generated map."""

    def test_header_matches_the_map_manifest(self) -> None:
        entries = header_entries()
        self.assertEqual(len(entries), len(make_map.SOUND_MANIFEST), "header and manifest differ in length")
        for index, (enum_index, enum_name) in enumerate(entries):
            self.assertEqual(enum_index, index, f"{enum_name} is out of order")
        names = sound_names_from_header()
        self.assertEqual(names, list(make_map.SOUND_MANIFEST), "SoundName order differs from SOUND_MANIFEST")
        self.assertEqual(len(set(names)), len(names), "duplicate sound name")
        self.assertEqual(len(names), 31, "the sound set is 31 entries")

    def test_every_manifest_entry_is_a_file(self) -> None:
        for name in make_map.SOUND_MANIFEST:
            with self.subTest(sound=name):
                path = SOUND_DIR / f"{name}.opus"
                self.assertTrue(path.is_file(), f"{path} is missing")
                blob = path.read_bytes()
                self.assertGreater(len(blob), 0, f"{path} is empty")
                self.assertTrue(blob.startswith(b"OggS"), f"{path} does not start with OggS")
                self.assertIn(b"OpusHead", blob[:256], f"{path} has no OpusHead")
                self.assertIn(b"OpusTags", blob[:4096], f"{path} has no OpusTags")

    def test_background_tracks_are_loops_and_cues_are_not(self) -> None:
        for name in make_map.SOUND_MANIFEST:
            with self.subTest(sound=name):
                comments = ogg_comment_strings((SOUND_DIR / f"{name}.opus").read_bytes())
                has_loop = any(comment.startswith("LOOP_START=") for comment in comments)
                self.assertEqual(has_loop, name in BACKGROUND_TRACKS, f"{name} loop tag is wrong")
                if has_loop:
                    loop_start = next(comment for comment in comments if comment.startswith("LOOP_START="))
                    self.assertEqual(loop_start, "LOOP_START=0", f"{name} loops from a non zero frame")

    def test_total_size_stays_inside_the_budget(self) -> None:
        total = sum((SOUND_DIR / f"{name}.opus").stat().st_size for name in make_map.SOUND_MANIFEST)
        self.assertLessEqual(total, MAX_TOTAL_BYTES, f"the sound set is {total} bytes")
        self.assertGreater(total, 0)

    def test_generated_map_carries_the_sound_set(self) -> None:
        blob = make_map.build_map()
        # check_map asserts the item order, the embedded name of every sound, the
        # loop sources of the six tracks, the two rotation envelopes and the room
        # coverage, so a successful return here is the check.
        make_map.check_map(blob)
        self.assertGreater(len(blob), 1000 * 1024, "the map should carry the audio")
        self.assertLess(len(blob), 1500 * 1024, "the map grew past the release budget")

    @unittest.skipUnless(OPUSFILE.is_file(), "the bundled opus decoder is not available")
    def test_every_file_decodes(self) -> None:
        opusfile = ctypes.CDLL(str(OPUSFILE))
        opusfile.op_open_memory.restype = ctypes.c_void_p
        opusfile.op_open_memory.argtypes = [ctypes.POINTER(ctypes.c_ubyte), ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)]
        opusfile.op_channel_count.argtypes = [ctypes.c_void_p, ctypes.c_int]
        opusfile.op_channel_count.restype = ctypes.c_int
        opusfile.op_pcm_total.argtypes = [ctypes.c_void_p, ctypes.c_int]
        opusfile.op_pcm_total.restype = ctypes.c_int64
        opusfile.op_read.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int16), ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
        opusfile.op_free.argtypes = [ctypes.c_void_p]

        for name in make_map.SOUND_MANIFEST:
            with self.subTest(sound=name):
                blob = (SOUND_DIR / f"{name}.opus").read_bytes()
                error = ctypes.c_int(0)
                source = (ctypes.c_ubyte * len(blob)).from_buffer_copy(blob)
                handle = opusfile.op_open_memory(source, len(blob), ctypes.byref(error))
                self.assertTrue(handle, f"{name}: op_open_memory failed with {error.value}")
                try:
                    channels = opusfile.op_channel_count(handle, -1)
                    total = opusfile.op_pcm_total(handle, -1)
                    self.assertGreater(total, 0, f"{name}: no frames")
                    self.assertIn(channels, (1, 2), f"{name}: {channels} channels")
                    pcm = (ctypes.c_int16 * (total * channels))()
                    position = 0
                    while position < total:
                        link = ctypes.c_int(0)
                        chunk = ctypes.cast(
                            ctypes.byref(pcm, position * channels * 2),
                            ctypes.POINTER(ctypes.c_int16),
                        )
                        read = opusfile.op_read(handle, chunk, total - position, ctypes.byref(link))
                        if read <= 0:
                            break
                        position += read
                    self.assertGreater(position, 0, f"{name}: decoded nothing")
                    peak = max(abs(value) for value in pcm[: position * channels])
                    self.assertGreater(peak, 0, f"{name}: decoded to silence")
                    self.assertLessEqual(peak, 32767, f"{name}: clipping")
                finally:
                    opusfile.op_free(handle)


if __name__ == "__main__":
    unittest.main()
