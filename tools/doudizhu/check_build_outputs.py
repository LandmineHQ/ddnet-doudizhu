"""Verify what a build produced: the generated map and the asset archive.

The release workflow builds three things that can drift apart: the map the
generator wrote, the archive the packaging step wrote, and the skins the server
manifest declares. This script checks that one build agrees with itself, so a
stale map or a short archive fails the build instead of reaching a release.

The expected number of skins comes from the same manifest the packaging step
uses, never from a constant here: adding a skin must not require editing three
copies of the number.

Usage:
    python tools/doudizhu/check_build_outputs.py \
        --map build/data/maps/doudizhu.map \
        --archive build/data/doudizhu-assets.zip
"""

import argparse
import hashlib
import pathlib
import sys
import zipfile

# The script is run both as `python tools/doudizhu/check_build_outputs.py` and as
# a module, so the directory has to be importable in the first case.
try:
    from . import check_skins
except ImportError:  # pragma: no cover - import style depends on the caller
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import check_skins

MAP_MEMBER = "data/maps/doudizhu.map"
SKIN_PREFIX = "data/skins/"
DEFAULT_SOURCE = "src/game/server/doudizhu/resources.cpp"


class CheckError(Exception):
    """A build output does not match what the sources require."""


def sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(map_path: pathlib.Path, archive_path: pathlib.Path, source: pathlib.Path) -> None:
    expected = check_skins.manifest(source)
    if not map_path.is_file():
        raise CheckError(f"the build did not generate {map_path}")
    if not archive_path.is_file():
        raise CheckError(f"the build did not package {archive_path}")
    if map_path.stat().st_size == 0:
        raise CheckError(f"{map_path} is empty")

    map_digest = sha256(map_path)

    try:
        archive = zipfile.ZipFile(archive_path)
    except zipfile.BadZipFile as error:
        raise CheckError(f"{archive_path} is not a readable archive: {error}") from error
    with archive:
        names = archive.namelist()
        broken = archive.testzip()
        if broken is not None:
            raise CheckError(f"corrupt member in {archive_path}: {broken}")
        if names.count(MAP_MEMBER) != 1:
            raise CheckError(f"{archive_path} carries {names.count(MAP_MEMBER)} copies of {MAP_MEMBER}")
        packed_digest = hashlib.sha256(archive.read(MAP_MEMBER)).hexdigest()

    # The archive must carry the map this build generated. A copy that happens
    # to sit in the source tree is not enough: the generator owns that file.
    if packed_digest != map_digest:
        raise CheckError(f"{archive_path} carries map {packed_digest}, the build generated {map_digest}")

    skins = [name for name in names if name.startswith(SKIN_PREFIX)]
    if len(skins) != len(expected):
        raise CheckError(f"{archive_path} carries {len(skins)} skins, the manifest declares {len(expected)}")
    present = {name[len(SKIN_PREFIX):].removesuffix(".png") for name in skins}
    missing = sorted(set(expected) - present)
    extra = sorted(present - set(expected))
    if missing:
        raise CheckError(f"skins missing from the archive: {', '.join(missing[:5])}")
    if extra:
        raise CheckError(f"skins in the archive but not in the manifest: {', '.join(extra[:5])}")
    for name in names:
        if ".." in name or name.startswith("/"):
            raise CheckError(f"unsafe member name in the archive: {name}")
    if len(names) != len(expected) + 1:
        raise CheckError(f"{archive_path} carries {len(names)} members, expected {len(expected) + 1}")

    print(
        f"map: {map_path} ({map_path.stat().st_size} bytes, sha256 {map_digest})\n"
        f"assets: {archive_path} ({archive_path.stat().st_size} bytes, "
        f"{len(names)} members: 1 map + {len(skins)} skins, sha256 {sha256(archive_path)})"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--map", required=True, help="the map the build generated")
    parser.add_argument("--archive", required=True, help="the archive the build packaged")
    parser.add_argument("--source", default=DEFAULT_SOURCE, help="resource manifest source")
    args = parser.parse_args()
    try:
        check(pathlib.Path(args.map), pathlib.Path(args.archive), pathlib.Path(args.source))
    except CheckError as error:
        print(f"build output check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
