"""Verify a built documentation site for the Dou Dizhu pages.

The site is also the skin host: the server config points clients at
`.../skins/`, and the same PNG files are served as raw static files. That makes
the layout of the built site part of the product, not just documentation, so a
short skin directory or a missing screenshot has to fail the build.

Expected skins come from the server manifest, so the check cannot go stale when
a skin is added. The number of screenshots is not fixed either: whatever the
documentation ships must arrive at the site.

The skin and map ZIP is a release asset. The client fetches one file per skin, so
the archive has no business on the site; a leftover copy from an older build
fails here instead of being published again.

Usage:
    python tools/doudizhu/check_site_output.py --dist docs/.vitepress/dist
"""

import argparse
import pathlib
import sys

try:
    from . import check_skins
except ImportError:  # pragma: no cover - import style depends on the caller
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import check_skins

try:
    from . import sync_official_skins
except ImportError:  # pragma: no cover - import style depends on the caller
    import sync_official_skins

DEFAULT_SOURCE = "src/game/server/doudizhu/resources.cpp"
DEFAULT_IMAGES_DIR = "docs/public/images"
SKIN_PREFIX = "ddz1_"


class CheckError(Exception):
    """The built site does not contain what the deployment needs."""


def check(dist: pathlib.Path, source: pathlib.Path, images_dir: pathlib.Path, mirror_dir: pathlib.Path | None = None) -> None:
    if not (dist / "index.html").is_file():
        raise CheckError(f"{dist} has no index.html; the site was not built")

    expected = sorted(check_skins.manifest(source))
    skin_dir = dist / "skins"
    # The game's own skins are published at both base URLs: a client with
    # `cl_download_community_skins 1` takes every skin, including `ddz1_*`, from
    # `skins/community/`, and the client does not fall back to `skins/`.
    skin_dirs = [skin_dir, skin_dir / "community"]
    for directory in skin_dirs:
        skins = sorted(path.name.removesuffix(".png") for path in directory.glob(f"{SKIN_PREFIX}*.png")) if directory.is_dir() else []
        if skins != expected:
            missing = sorted(set(expected) - set(skins))
            extra = sorted(set(skins) - set(expected))
            raise CheckError(f"{directory} does not match the manifest (missing: {missing[:5]}, extra: {extra[:5]})")

    archive_path = dist / "downloads" / "doudizhu-assets.zip"
    if archive_path.is_file():
        raise CheckError(
            f"{archive_path} is published; the skin and map archive is a release asset, "
            "the site only serves the skins one by one"
        )

    shipped_images = {path.name for path in images_dir.glob("*") if path.is_file()} if images_dir.is_dir() else set()
    deployed_images = {path.name for path in (dist / "images").glob("*") if path.is_file()} if (dist / "images").is_dir() else set()
    if shipped_images != deployed_images:
        raise CheckError(
            f"the site carries {sorted(deployed_images)} screenshots, the documentation ships {sorted(shipped_images)}"
        )

    print(
        f"site: {dist} (index.html present, {len(expected)} skins matching the manifest in both skin roots, "
        f"{len(deployed_images)} screenshots)"
    )
    if mirror_dir is not None:
        try:
            sync_official_skins.check_mirror(dist, mirror_dir)
        except sync_official_skins.SyncError as error:
            raise CheckError(str(error)) from error
        licenses = mirror_dir / sync_official_skins.LICENSES_NAME
        if not licenses.is_file():
            raise CheckError(f"{licenses} is missing; the skin mirror ships its attribution table")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dist", required=True, help="the built VitePress output directory")
    parser.add_argument("--source", default=DEFAULT_SOURCE, help="resource manifest source")
    parser.add_argument("--images-dir", default=DEFAULT_IMAGES_DIR, help="screenshots the documentation ships")
    parser.add_argument(
        "--mirror-dir",
        default=None,
        help="also verify the official skin mirror in this directory (manifest, every PNG hash and LICENSES.md)",
    )
    args = parser.parse_args()
    try:
        check(
            pathlib.Path(args.dist),
            pathlib.Path(args.source),
            pathlib.Path(args.images_dir),
            pathlib.Path(args.mirror_dir) if args.mirror_dir else None,
        )
    except CheckError as error:
        print(f"site check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
