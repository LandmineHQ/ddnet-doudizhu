"""Package the generated Dou Dizhu map and the skin files into one ZIP.

The script is the single packaging step of the project: the local build, the CI
artifacts and the release archives all use it, so the files a client downloads
and the files the server ships cannot drift apart. Running it with
`--pages-public-dir` additionally republishes the raw skins of the documentation
site; the ZIP itself stays a build and release artifact and is never served as a
page of that site, because the client fetches one file per skin.

Inputs:
  * the programmatically generated map (`tools/doudizhu/make_map.py` writes it);
  * the canonical `ddz1_*.png` files in `data/skins`.

The skin list is not duplicated here. `check_skins.manifest` derives it from
`src/game/server/doudizhu/resources.cpp`, which is the list the server actually
projects, so a skin that exists but is not in the server manifest (or the other
way round) fails the package instead of being silently dropped.

The ZIP is reproducible: members are sorted, every member carries the same fixed
timestamp and Unix mode, and the file is replaced atomically, so building twice
from the same inputs yields the same SHA-256. That is what lets the release job
compare artifacts across runners.

Only the Python standard library is used: the packaging step runs on every CI
platform without installing anything.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import zipfile
from dataclasses import dataclass
from pathlib import Path

try:
    from . import check_skins
except ImportError:  # `python tools/doudizhu/package_assets.py`
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import check_skins

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
# Dou Dizhu skins are the DDNet tee skin size. The client scales them, but a
# wrongly generated file is usually a wrong canvas rather than a wrong drawing,
# so the package refuses anything else.
EXPECTED_PNG_WIDTH = 512
EXPECTED_PNG_HEIGHT = 256
# IHDR is the first chunk and has a fixed layout: 4 byte length, 4 byte type,
# 13 byte data (width, height, bit depth, colour type, compression, filter,
# interlace).
IHDR_LENGTH = 13
# Every member of the archive uses the same timestamp so the bytes do not depend
# on when the package was built. 1980-01-01 is the earliest DOS date a ZIP can
# represent, which is what makes the value accepted by every extractor.
FIXED_ZIP_TIME = (1980, 1, 1, 0, 0, 0)
MEMBER_MODE = 0o100644
# Relative paths inside the archive. The archive is a drop in replacement for
# the two directories of a server installation.
MAP_MEMBER = "data/maps/doudizhu.map"
SKIN_MEMBER_PREFIX = "data/skins/"
# Name of the download on the documentation site.
DOWNLOAD_NAME = "doudizhu-assets.zip"


class PackageError(RuntimeError):
    """A package input is not the one the server expects."""


@dataclass(frozen=True)
class PackageResult:
    output: Path
    sha256: str
    members: tuple[str, ...]
    skin_count: int
    map_bytes: int

    @property
    def size(self) -> int:
        return self.output.stat().st_size


def read_png_size(path: Path) -> tuple[int, int]:
    """Return the IHDR size of a PNG, or raise when the file is not one."""
    with path.open("rb") as handle:
        header = handle.read(len(PNG_SIGNATURE) + 8 + IHDR_LENGTH)
    if len(header) < len(PNG_SIGNATURE) + 8 + IHDR_LENGTH:
        raise PackageError(f"{path}: file is too short to be a PNG")
    if header[: len(PNG_SIGNATURE)] != PNG_SIGNATURE:
        raise PackageError(f"{path}: missing PNG signature")
    length, chunk = struct.unpack(">I4s", header[len(PNG_SIGNATURE) : len(PNG_SIGNATURE) + 8])
    if chunk != b"IHDR" or length != IHDR_LENGTH:
        raise PackageError(f"{path}: first chunk is {chunk!r} of length {length}, expected IHDR of {IHDR_LENGTH}")
    width, height = struct.unpack(">II", header[len(PNG_SIGNATURE) + 8 : len(PNG_SIGNATURE) + 8 + 8])
    return width, height


def expected_skin_names(source: Path) -> list[str]:
    """The skin names of the server manifest, checked for duplicates."""
    names = check_skins.manifest(source)
    if len(set(names)) != len(names):
        duplicates = sorted({name for name in names if names.count(name) > 1})
        raise PackageError(f"manifest has duplicate skin names: {duplicates}")
    if not names:
        raise PackageError("manifest is empty")
    return names


def collect_skin_files(skins_dir: Path, expected: list[str]) -> list[Path]:
    """Resolve one file per expected skin, failing on missing or extra files.

    `ddz1_*.png` is the whole namespace of the game's skins, so a mismatch in
    either direction is a packaging bug rather than a file to skip: a missing one
    would break a card face at the table, an extra one would ship art the server
    never lists.
    """
    if not skins_dir.is_dir():
        raise PackageError(f"{skins_dir}: not a directory")
    found = {path.stem: path for path in skins_dir.glob("ddz1_*.png")}
    missing = [name for name in expected if name not in found]
    extra = sorted(set(found) - set(expected))
    if missing:
        raise PackageError(f"{skins_dir}: missing {len(missing)} skin(s): {missing[:8]}")
    if extra:
        raise PackageError(f"{skins_dir}: {len(extra)} skin file(s) are not in the manifest: {extra[:8]}")
    return [found[name] for name in expected]


def check_skin_size(path: Path) -> None:
    width, height = read_png_size(path)
    if (width, height) != (EXPECTED_PNG_WIDTH, EXPECTED_PNG_HEIGHT):
        raise PackageError(f"{path}: PNG is {width}x{height}, expected {EXPECTED_PNG_WIDTH}x{EXPECTED_PNG_HEIGHT}")


def write_zip(output: Path, map_path: Path, skin_paths: list[Path]) -> tuple[str, tuple[str, ...]]:
    """Write the archive atomically and return its SHA-256 and member list."""
    if not map_path.is_file():
        raise PackageError(f"{map_path}: generated map not found, run tools/doudizhu/make_map.py first")
    if map_path.stat().st_size == 0:
        raise PackageError(f"{map_path}: generated map is empty")

    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_name(output.name + ".tmp")
    members: list[str] = []
    with zipfile.ZipFile(temporary, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        entries = [(MAP_MEMBER, map_path)] + [
            (SKIN_MEMBER_PREFIX + path.name, path) for path in skin_paths
        ]
        # Sorted by member name: the map lands before the skins, and the skins are
        # in manifest order, which is already a deterministic ordering.
        for name, source in sorted(entries, key=lambda entry: entry[0]):
            info = zipfile.ZipInfo(name, date_time=FIXED_ZIP_TIME)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.create_system = 3
            info.external_attr = MEMBER_MODE << 16
            archive.writestr(info, source.read_bytes())
            members.append(name)

    digest = hashlib.sha256(temporary.read_bytes()).hexdigest()
    os.replace(temporary, output)
    return digest, tuple(members)


def sync_pages_public(pages_public_dir: Path, skin_paths: list[Path]) -> Path:
    """Copy the raw skins into the documentation site's public dir.

    The site serves the same PNGs the client downloads one by one, so the
    documentation deployment is also the skin host: no second web server and no
    token are needed. Both targets are rewritten from the canonical files, which
    makes the step idempotent.

    The ZIP is deliberately not published here. The client never fetches it,
    because it loads one file per skin from the two base URLs, and the archive is
    a release asset. A copy under `downloads/` would only be another file to keep
    in sync, so a leftover one from an older checkout is removed.

    The game's own card art is published twice, at `skins/` and at
    `skins/community/`. A client with `cl_download_community_skins 1` takes every
    skin, including `ddz1_*`, from the community base URL
    (`src/game/client/components/skins.cpp` selects exactly one base URL, it does
    not fall back), so the community copy is what keeps the cards readable for
    those clients. The two copies stay byte for byte identical.
    """
    skins_targets = [pages_public_dir / "skins", pages_public_dir / "skins" / "community"]
    for target in skins_targets:
        target.mkdir(parents=True, exist_ok=True)

    expected = {path.name for path in skin_paths}
    for skins_target in skins_targets:
        # Stale files of a previous manifest would be published but never
        # referenced; only the game's own namespace is cleaned, nothing else in
        # the public dir.
        for stale in skins_target.glob("ddz1_*.png"):
            if stale.name not in expected:
                stale.unlink()
        for path in skin_paths:
            target = skins_target / path.name
            temporary = target.with_name(target.name + ".tmp")
            temporary.write_bytes(path.read_bytes())
            os.replace(temporary, target)

    # Exactly this file, not the whole directory: `downloads/` is not ours.
    former_archive = pages_public_dir / "downloads" / DOWNLOAD_NAME
    if former_archive.is_file():
        former_archive.unlink()
    return skins_targets[0]


def package_assets(
    map_path: Path,
    skins_dir: Path,
    output: Path,
    source: Path,
    pages_public_dir: Path | None = None,
) -> PackageResult:
    """Validate every input, then write the archive and the optional site skins."""
    expected = expected_skin_names(source)
    skin_paths = collect_skin_files(skins_dir, expected)
    for path in skin_paths:
        check_skin_size(path)
    digest, members = write_zip(output, map_path, skin_paths)
    if len(members) != len(expected) + 1:
        raise PackageError(f"archive has {len(members)} members, expected {len(expected) + 1}")
    if pages_public_dir is not None:
        sync_pages_public(pages_public_dir, skin_paths)
    return PackageResult(
        output=output,
        sha256=digest,
        members=members,
        skin_count=len(expected),
        map_bytes=map_path.stat().st_size,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--map", required=True, help="generated data/maps/doudizhu.map")
    parser.add_argument("--skins-dir", required=True, help="directory with the canonical ddz1_*.png files")
    parser.add_argument("--output", required=True, help="archive to write, e.g. data/doudizhu-assets.zip")
    parser.add_argument(
        "--source",
        default="src/game/server/doudizhu/resources.cpp",
        help="resource manifest source, used to derive the expected skin list",
    )
    parser.add_argument(
        "--pages-public-dir",
        default=None,
        help="optional VitePress public dir; writes skins/ into it, never the archive",
    )
    args = parser.parse_args()

    try:
        result = package_assets(
            map_path=Path(args.map),
            skins_dir=Path(args.skins_dir),
            output=Path(args.output),
            source=Path(args.source),
            pages_public_dir=Path(args.pages_public_dir) if args.pages_public_dir else None,
        )
    except PackageError as error:
        print(f"package failed: {error}", file=sys.stderr)
        return 1

    print(
        f"wrote {result.output} ({result.size} bytes, {len(result.members)} members: "
        f"1 map of {result.map_bytes} bytes + {result.skin_count} skins, sha256 {result.sha256})"
    )
    if args.pages_public_dir:
        print(f"published skins under {args.pages_public_dir}; the archive stays a release asset")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
