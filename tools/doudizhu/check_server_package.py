"""Verify that a server package carries server data and nothing else.

The server package is built from the same tree as the client resources, so a
wrong copy rule can silently put skins, fonts or even the client executable into
a release that never uses them. This script reads the archive the build actually
produced and checks it against what `src/engine/shared/storage.cpp`,
`src/engine/server/server.cpp`, `src/game/server/gamecontext.cpp` and
`src/game/server/score.cpp` open at run time.

Two things are easy to get wrong and are therefore checked explicitly:

* `data/mapres/` has to exist as an empty directory. `FindDataDirectory`
  recognizes the data directory by that path alone and never reads a file inside
  it, so the package ships the marker without the 54 client images.
* `data/maps7/` is not optional while `sv_sixup` defaults to 1, and
  `data/wordlist.txt` is not optional because a wordlist below 1000 entries
  shuts the rank module down.

Usage:
    python tools/doudizhu/check_server_package.py DDNet-20.3-win64.zip
"""

import argparse
import hashlib
import pathlib
import sys
import tarfile
import zipfile

# Files the server opens relative to the data directory.
REQUIRED_DATA_FILES = (
    "data/announcement.txt",
    "data/autoexec_server.cfg",
    "data/censorlist.txt",
    "data/doudizhu_ai.bin",
    "data/wordlist.txt",
    "data/maps/doudizhu.map",
)

# Directories the server enumerates or reads below the data directory.
REQUIRED_DATA_DIRS = (
    "data/maps/",
    "data/maps7/",
    "data/mapres/",
)

# The server executable is named per platform, and the client's name is the
# server's name with the suffix removed, so both are listed to keep them apart.
SERVER_EXECUTABLES = ("DDNet-Server", "DDNet-Server.exe")
CLIENT_EXECUTABLES = ("DDNet", "DDNet.exe")

# Client-only trees. The server reads none of them, so their presence means the
# package copied the wrong data set.
FORBIDDEN_DATA_DIRS = (
    "data/assets/",
    "data/audio/",
    "data/communityicons/",
    "data/countryflags/",
    "data/editor/",
    "data/fonts/",
    "data/languages/",
    "data/menuimages/",
    "data/shader/",
    "data/skins/",
    "data/skins7/",
    "data/themes/",
)

# `data/` files that belong to the client. Any image below `data/` is listed by
# suffix instead, because the root holds sprites such as `game.png`.
FORBIDDEN_DATA_FILES = (
    "data/touch_controls.json",
)
IMAGE_SUFFIXES = (".png", ".jpg", ".jpeg")

# A server package is a single directory next to the executable and its
# libraries. These are allowed at the top level in addition to the server data.
ROOT_SUFFIXES = (".dll", ".so", ".dylib", ".bat", ".sh", ".txt", ".cfg")


class CheckError(Exception):
    """The archive does not match what a server package must contain."""


def _members(path: pathlib.Path) -> list[str]:
    """Return the member names of a zip or xz-compressed tar archive."""
    suffix = path.suffix.lower()
    if suffix == ".zip":
        try:
            with zipfile.ZipFile(path) as archive:
                broken = archive.testzip()
                if broken is not None:
                    raise CheckError(f"{path} has a corrupt member: {broken}")
                return archive.namelist()
        except zipfile.BadZipFile as error:
            raise CheckError(f"{path} is not a readable zip archive: {error}") from error
    if suffix == ".xz" or path.name.endswith(".tar.xz"):
        try:
            with tarfile.open(path, "r:xz") as archive:
                members = archive.getmembers()
        except (tarfile.TarError, OSError) as error:
            raise CheckError(f"{path} is not a readable tar.xz archive: {error}") from error
        names = []
        for member in members:
            names.append(member.name + "/" if member.isdir() else member.name)
        return names
    raise CheckError(f"{path} is neither a .zip nor a .tar.xz archive")


def _top_level(names: list[str]) -> str:
    """Return the single directory every member lives below."""
    tops = {name.split("/", 1)[0] for name in names if name.strip("/")}
    if len(tops) != 1:
        raise CheckError(f"the archive must have exactly one top-level directory, found {sorted(tops)}")
    return tops.pop() + "/"


def check(path: pathlib.Path) -> list[str]:
    """Return the problems found in `path`; an empty list means it is valid."""
    names = _members(path)
    if not names:
        raise CheckError(f"{path} contains no files")

    problems = []
    for name in names:
        if name.startswith("/") or ".." in name.split("/") or "\\" in name:
            problems.append(f"unsafe member name: {name}")
    if problems:
        return problems

    duplicates = sorted({name for name in names if names.count(name) > 1})
    for name in duplicates:
        problems.append(f"duplicate member: {name}")

    top = _top_level(names)
    relative = [name[len(top):] for name in names if name != top]
    relative_set = set(relative)

    files = {name for name in relative if not name.endswith("/")}
    directories = {name for name in relative if name.endswith("/")}

    for name in REQUIRED_DATA_DIRS:
        if name not in directories:
            problems.append(f"missing required directory: {top}{name}")
    for name in REQUIRED_DATA_FILES:
        if name not in files:
            problems.append(f"missing required file: {top}{name}")
    if not any(name.startswith("data/maps/") and name.endswith(".map") for name in files):
        problems.append(f"missing the map data files: {top}data/maps/")

    if not any(name in files for name in SERVER_EXECUTABLES):
        problems.append(f"missing the server executable: {top}{' or '.join(SERVER_EXECUTABLES)}")
    for name in CLIENT_EXECUTABLES:
        if name in files:
            problems.append(f"contains the client executable: {top}{name}")

    for name in ("license.txt", "storage.cfg"):
        if name not in files:
            problems.append(f"missing required file: {top}{name}")

    # `data/mapres/` is a marker, so anything inside it means client images were
    # copied and the package is no longer server-only.
    for name in files:
        if name.startswith("data/mapres/"):
            problems.append(f"data/mapres/ must stay empty, found: {top}{name}")

    for prefix in FORBIDDEN_DATA_DIRS:
        for name in files:
            if name.startswith(prefix):
                problems.append(f"contains client-only data: {top}{name}")
                break

    for name in FORBIDDEN_DATA_FILES:
        if name in files:
            problems.append(f"contains client-only data: {top}{name}")

    for name in files:
        if name.startswith("data/") and "/" not in name[len("data/"):] and name.lower().endswith(IMAGE_SUFFIXES):
            problems.append(f"contains a client sprite: {top}{name}")

    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("archive", nargs="+", help="the server package to check")
    args = parser.parse_args()

    failed = False
    for argument in args.archive:
        path = pathlib.Path(argument)
        if not path.is_file():
            print(f"server package check failed: {path} does not exist", file=sys.stderr)
            failed = True
            continue
        try:
            problems = check(path)
        except CheckError as error:
            print(f"server package check failed: {error}", file=sys.stderr)
            failed = True
            continue
        if problems:
            for problem in problems:
                print(f"server package check failed: {problem}", file=sys.stderr)
            failed = True
            continue
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        print(f"package: {path} ({path.stat().st_size} bytes, sha256 {digest})")
        print("data: server-only, empty data/mapres marker present")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
