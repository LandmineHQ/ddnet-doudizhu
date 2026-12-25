"""Mirror the official DDNet skin database into the documentation site.

The server tells every client to download skins from the documentation site
(`sv_ddz_skin_download_url`). A player whose skin is not part of the Dou Dizhu
card art therefore still asks this site first, not the official database. If
the requested file is missing, GitHub Pages answers 404 and the client draws the
default tee. This script removes that gap by copying the official database into
the same static directory, under the names the client already requests:

    skins/<name>.png                  official "normal" skin
    skins/uhd/<name>.png              the same skin, UHD variant
    skins/community/<name>.png        official "community" skin
    skins/community/uhd/<name>.png    the same skin, UHD variant

That is exactly the URL layout of the official client defaults
`cl_skin_download_url` and `cl_skin_community_download_url`, so no client change
and no redirect is required. A client with `cl_download_community_skins 0`
requests the first pair; one with the switch on requests the second pair. The
client chooses exactly one base and never falls back to the other. To make
every skin work regardless of that switch, each official entry is also
cross-published into the other root (standard and UHD, when present). If both
categories define a name that is equal ignoring case, each category keeps its
own upstream file instead, so no skin is overwritten and Windows/macOS
checkouts do not collide. The Dou Dizhu card art keeps its own `ddz1_*`
namespace and is not touched by this script.

Source of truth is the catalog the official site itself loads,
`<source-base>/skins.json`, plus one PNG per catalog entry. Each mirrored PNG is
verified (PNG signature, complete chunk chain up to IEND, non-empty, bounded
size) before it is published.

Licensing: the catalog carries a per-skin `creator` and `license` label. This
script copies those labels verbatim into `manifest.json` and `LICENSES.md`; it
does not reinterpret them, does not treat `unknown` as permissive, and does not
claim that the whole database shares one license.

Update model: the new catalog and every new or changed PNG are downloaded into a
staging directory first. Only after all of them are present and verified does the
published tree change, so a network failure leaves the previous mirror intact.
The result is then committed by the scheduled workflow, which is also what makes
the change go through the normal build and GitHub Pages deployment.

Usage:
    python tools/doudizhu/sync_official_skins.py
    python tools/doudizhu/sync_official_skins.py --sync-local-copies
    python tools/doudizhu/sync_official_skins.py --check-only
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

DEFAULT_SOURCE_BASE = "https://skins.ddnet.org/skin/"
DEFAULT_MIRROR_DIR = "docs/public/mirrors/ddnet-skins"
DEFAULT_PAGES_PUBLIC_DIR = "docs/public"
CATALOG_NAME = "skins.json"
MANIFEST_NAME = "manifest.json"
LICENSES_NAME = "LICENSES.md"
RAW_CATALOG_NAME = "source-skins.json"
SCHEMA_VERSION = 1
# Every `ddz1_*` file belongs to the card art package. A catalog entry with that
# prefix would silently replace a card face, so it is rejected.
RESERVED_PREFIX = "ddz1_"
# The largest official skin observed is well below this; anything bigger is not
# a tee skin and must not be written.
MAX_PNG_BYTES = 20 * 1024 * 1024
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
USER_AGENT = "ddnet-doudizhu-skin-mirror/1 (+https://github.com/LandmineHQ/ddnet-doudizhu)"
REQUEST_TIMEOUT = 30.0
MAX_WORKERS = 8
RETRY_DELAYS = (1.0, 2.0, 4.0)
# Both official categories are mirrored. Each is served from its own base URL, so
# the type also decides the directory prefix below. A type not listed here is an
# error: an unknown category must not slip into `skins/`.
ALLOWED_TYPES = ("normal", "community")
# Print a progress line every this many checked images, so a multi-minute first
# run is not silent.
PROGRESS_EVERY = 250
# A skin name becomes a path component and part of a URL. The official catalog
# uses spaces and mixed case, so both are allowed; separators, control
# characters and dot-only names are not.
INVALID_NAME = re.compile(r"[\x00-\x1f\x7f/\\]")
# Relative directories inside the site's `skins/` tree. The empty prefix is the
# normal database, which is what `cl_skin_download_url` points at; `community`
# is the second database behind `cl_skin_community_download_url`.
TYPE_DIRS = {"normal": "", "community": "community"}
# The other root each entry is cross-published into: a client with
# `cl_download_community_skins 1` only requests `community/`, and a client
# without it only requests the normal root.
OTHER_TYPES = {"normal": "community", "community": "normal"}


def _relative_path(skin_type: str, name: str, *, uhd: bool = False) -> str:
    base = TYPE_DIRS[skin_type]
    prefix = f"{base}/" if base else ""
    return f"{prefix}uhd/{name}.png" if uhd else f"{prefix}{name}.png"


def cross_category_mirrors(records: list[dict]) -> dict[str, tuple[str, str]]:
    """Published path -> (source path, sha256) for cross-category copies.

    Every official entry is published into the other skin root so a client
    chooses either URL base and still finds the skin. If the other category
    defines the same name ignoring case, neither entry is mirrored: each keeps
    its own upstream file and a case-insensitive checkout stays collision free.
    """
    names_by_type: dict[str, set[str]] = {skin_type: set() for skin_type in ALLOWED_TYPES}
    for record in records:
        if not isinstance(record, dict):
            continue
        skin_type = record.get("type")
        name = record.get("name")
        if skin_type in names_by_type and isinstance(name, str) and name:
            names_by_type[skin_type].add(name.casefold())
    mirrors: dict[str, tuple[str, str]] = {}
    for record in records:
        if not isinstance(record, dict):
            continue
        skin_type = record.get("type")
        name = record.get("name")
        if skin_type not in OTHER_TYPES or not isinstance(name, str) or not name:
            continue
        other_type = OTHER_TYPES[skin_type]
        if name.casefold() in names_by_type[other_type]:
            continue
        for key, is_uhd in (("standard", False), ("uhd", True)):
            item = record.get(key)
            if not isinstance(item, dict):
                continue
            source = item.get("path")
            digest = item.get("sha256")
            if not isinstance(source, str) or not isinstance(digest, str):
                continue
            mirrors[_relative_path(other_type, name, uhd=is_uhd)] = (source, digest)
    return mirrors


def managed_paths(manifest: dict) -> set[str]:
    """Every published path the previous manifest owned, primary and mirror."""
    records = manifest.get("skins")
    mirrors = cross_category_mirrors(records if isinstance(records, list) else [])
    return set(previous_images(manifest)) | set(mirrors)


class SyncError(RuntimeError):
    """The mirror cannot be produced from the fetched catalog."""


@dataclass(frozen=True)
class SkinEntry:
    name: str
    type: str
    uhd: bool
    creator: str
    license: str
    skinpack: str
    date: str
    gameversion: str

    @property
    def key(self) -> tuple[str, str]:
        return (self.type, self.name)

    def relative_paths(self) -> list[str]:
        """Site relative paths this entry occupies, standard first, then UHD."""
        paths = [_relative_path(self.type, self.name)]
        if self.uhd:
            paths.append(_relative_path(self.type, self.name, uhd=True))
        return paths


@dataclass
class Catalog:
    source_base: str
    catalog_url: str
    raw: bytes
    entries: list[SkinEntry]
    # Declared by the server, kept for the report but not trusted on its own.
    upstream_version: str = ""


@dataclass
class SyncResult:
    mirror_dir: Path
    added: list[str] = field(default_factory=list)
    updated: list[str] = field(default_factory=list)
    unchanged: list[str] = field(default_factory=list)
    removed: list[str] = field(default_factory=list)
    downloaded_bytes: int = 0
    catalog_sha256: str = ""

    @property
    def changed(self) -> bool:
        return bool(self.added or self.updated or self.removed)


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


@dataclass(frozen=True)
class Fetched:
    """One response: either new bytes, or a 304 confirming the cached copy."""

    data: bytes | None
    etag: str | None
    last_modified: str | None

    @property
    def not_modified(self) -> bool:
        return self.data is None


def _fetch(
    url: str,
    *,
    allow_http: bool,
    etag: str | None = None,
    last_modified: str | None = None,
    timeout: float = REQUEST_TIMEOUT,
) -> Fetched:
    """GET a URL, retrying only the failures that can be transient.

    A 4xx other than 429 is reported immediately: retrying a 404 three times
    neither helps nor keeps the log readable.

    Passing `etag` or `last_modified` turns the request into a conditional one.
    The official database publishes an ETag per skin, and that is what makes a
    daily sync of thousands of images cheap while still detecting an image that
    was replaced upstream: comparing the local file only against the previous
    manifest would never see such a replacement.
    """
    headers = {"User-Agent": USER_AGENT}
    if etag:
        headers["If-None-Match"] = etag
    if last_modified:
        headers["If-Modified-Since"] = last_modified
    for attempt, delay in enumerate((0.0,) + RETRY_DELAYS):
        if delay:
            time.sleep(delay)
        request = urllib.request.Request(url, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                data = response.read(MAX_PNG_BYTES + 1)
                if len(data) > MAX_PNG_BYTES:
                    raise SyncError(f"{url}: response exceeds {MAX_PNG_BYTES} bytes")
                return Fetched(data, response.headers.get("ETag"), response.headers.get("Last-Modified"))
        except urllib.error.HTTPError as error:
            if error.code == 304:
                return Fetched(None, error.headers.get("ETag") or etag, error.headers.get("Last-Modified") or last_modified)
            if error.code == 429 or error.code >= 500:
                if attempt == len(RETRY_DELAYS):
                    raise SyncError(f"{url}: HTTP {error.code} after {attempt + 1} attempts") from error
                continue
            raise SyncError(f"{url}: HTTP {error.code}") from error
        except (urllib.error.URLError, TimeoutError, OSError) as error:
            if attempt == len(RETRY_DELAYS):
                raise SyncError(f"{url}: {error} after {attempt + 1} attempts") from error
    raise SyncError(f"{url}: unreachable")  # pragma: no cover - loop always returns or raises


def _check_scheme(base: str, allow_http: bool) -> None:
    scheme = urllib.parse.urlsplit(base).scheme
    if scheme == "https":
        return
    if scheme == "http" and allow_http:
        return
    raise SyncError(f"{base}: expected an https source base" + (" or --allow-http" if scheme == "http" else ""))


def validate_name(name: str) -> None:
    if not name or name in {".", ".."}:
        raise SyncError(f"catalog entry has an unusable skin name {name!r}")
    if INVALID_NAME.search(name):
        raise SyncError(f"catalog entry has a name with a path separator or control character: {name!r}")
    if name.startswith("."):
        raise SyncError(f"catalog entry has a hidden-file skin name: {name!r}")
    if name.lower().startswith(RESERVED_PREFIX):
        raise SyncError(f"catalog entry {name!r} collides with the Dou Dizhu card art namespace")
    # A trailing ".png" would publish `<name>.png.png`, which no client requests.
    if name.lower().endswith(".png"):
        raise SyncError(f"catalog entry {name!r} already carries the .png suffix")


def validate_png(data: bytes, origin: str) -> None:
    """Reject anything that is not a complete PNG.

    The client loads the response as a PNG and logs an error otherwise, which
    would leave a broken tee; a truncated mirror file is worse than a 404
    because it never recovers.
    """
    if len(data) < len(PNG_SIGNATURE) + 12:
        raise SyncError(f"{origin}: not a PNG (too short)")
    if data[: len(PNG_SIGNATURE)] != PNG_SIGNATURE:
        raise SyncError(f"{origin}: not a PNG (missing signature)")
    offset = len(PNG_SIGNATURE)
    seen_iend = False
    while offset + 12 <= len(data):
        length = int.from_bytes(data[offset : offset + 4], "big")
        chunk_type = data[offset + 4 : offset + 8]
        end = offset + 12 + length
        if end > len(data):
            raise SyncError(f"{origin}: truncated {chunk_type!r} chunk")
        offset = end
        if chunk_type == b"IEND":
            seen_iend = True
            break
    if not seen_iend:
        raise SyncError(f"{origin}: PNG has no IEND chunk")


def parse_catalog(payload: bytes, catalog_url: str, source_base: str) -> Catalog:
    try:
        document = json.loads(payload.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise SyncError(f"{catalog_url}: not valid JSON ({error})") from error
    if not isinstance(document, dict) or not isinstance(document.get("skins"), list):
        raise SyncError(f"{catalog_url}: expected an object with a 'skins' list")
    raw_entries = document["skins"]
    if not raw_entries:
        raise SyncError(f"{catalog_url}: the catalog is empty")

    entries: list[SkinEntry] = []
    seen: dict[tuple[str, str], str] = {}
    # The checkout on CI is case-insensitive on macOS and Windows, so two names
    # that differ only in case would silently overwrite each other there and
    # produce a GitHub Pages tree that no longer matches this manifest.
    seen_folded: dict[tuple[str, str], str] = {}
    for index, item in enumerate(raw_entries):
        if not isinstance(item, dict):
            raise SyncError(f"{catalog_url}: entry {index} is not an object")
        name = item.get("name")
        skin_type = item.get("type")
        if not isinstance(name, str) or not name:
            raise SyncError(f"{catalog_url}: entry {index} has no name")
        if skin_type not in ALLOWED_TYPES:
            raise SyncError(f"{catalog_url}: entry {name!r} has unsupported type {skin_type!r}")
        validate_name(name)
        if item.get("imgtype", "png") != "png":
            raise SyncError(f"{catalog_url}: entry {name!r} has image type {item.get('imgtype')!r}, expected png")
        if item.get("bodypart", "full") != "full":
            raise SyncError(f"{catalog_url}: entry {name!r} is a {item.get('bodypart')!r} skin; only full skins are mirrored")
        hd = item.get("hd")
        if not isinstance(hd, dict) or not isinstance(hd.get("uhd"), bool):
            raise SyncError(f"{catalog_url}: entry {name!r} has no boolean hd.uhd flag")
        entry = SkinEntry(
            name=name,
            type=skin_type,
            uhd=hd["uhd"],
            creator=str(item.get("creator", "") or ""),
            license=str(item.get("license", "") or ""),
            skinpack=str(item.get("skinpack", "") or ""),
            date=str(item.get("date", "") or ""),
            gameversion=str(item.get("gameversion", "") or ""),
        )
        previous = seen.get(entry.key)
        if previous is not None:
            raise SyncError(f"{catalog_url}: {entry.type}/{name!r} appears twice (first at entry {previous})")
        folded = (entry.type, name.casefold())
        clash = seen_folded.get(folded)
        if clash is not None:
            raise SyncError(
                f"{catalog_url}: {entry.type}/{name!r} differs only in case from {clash!r}; "
                "a case-insensitive checkout would overwrite one of them"
            )
        seen_folded[folded] = name
        seen[entry.key] = str(index)
        entries.append(entry)

    if not entries:
        raise SyncError(f"{catalog_url}: no mirrorable {ALLOWED_TYPES} entries")
    return Catalog(
        source_base=source_base,
        catalog_url=catalog_url,
        raw=payload,
        entries=entries,
        upstream_version=str(document.get("version", "")),
    )


def png_urls(catalog: Catalog, entry: SkinEntry) -> dict[str, str]:
    """Absolute source URL per mirrored path, in the same order as the paths."""
    base = catalog.source_base
    if not base.endswith("/"):
        base += "/"
    prefix = TYPE_DIRS[entry.type] + "/" if TYPE_DIRS[entry.type] else ""
    quoted = urllib.parse.quote(entry.name, safe="")
    urls = {f"{prefix}{entry.name}.png": f"{base}{prefix}{quoted}.png"}
    if entry.uhd:
        urls[f"{prefix}uhd/{entry.name}.png"] = f"{base}{prefix}uhd/{quoted}.png"
    return urls


def load_previous_manifest(mirror_dir: Path) -> dict:
    path = mirror_dir / MANIFEST_NAME
    if not path.is_file():
        return {}
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise SyncError(f"{path}: unreadable previous manifest ({error})") from error
    if not isinstance(document, dict) or document.get("schema_version") != SCHEMA_VERSION:
        return {}
    return document


def previous_images(manifest: dict) -> dict[str, dict]:
    """Image path -> its previous record, including cache validators."""
    images: dict[str, dict] = {}
    for record in manifest.get("skins", []):
        if not isinstance(record, dict):
            continue
        for key in ("standard", "uhd"):
            item = record.get(key)
            if isinstance(item, dict) and isinstance(item.get("path"), str):
                images[item["path"]] = item
    return images


def _write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_bytes(data)
    os.replace(temporary, path)


def _licenses_markdown(catalog: Catalog, manifest: dict) -> str:
    upstream_images = sum(len(entry.relative_paths()) for entry in catalog.entries)
    published_images = upstream_images + len(cross_category_mirrors(manifest["skins"]))
    lines = [
        "# DDNet skin mirror",
        "",
        "This directory is a byte-for-byte mirror of the official DDNet skin",
        "database: both its `normal` entries (served from the default",
        "`cl_skin_download_url`) and its `community` entries (served from",
        f"`cl_skin_community_download_url`), generated from <{catalog.catalog_url}>; it",
        "is not a re-licensing of them.",
        "Each entry is also published into the other skin root (`skins/` and",
        "`skins/community/`, plus `uhd/` when present) unless the other category",
        "defines the same name ignoring case, in which case each category keeps its",
        "own file. That keeps skins available regardless of",
        "`cl_download_community_skins`, because the client picks one base URL and",
        "never falls back to the other.",
        "Each skin keeps the creator and license label the official catalog publishes.",
        "Where that label is `unknown`, this mirror makes no claim about reuse.",
        "",
        f"Catalog version: `{catalog.upstream_version or 'unspecified'}`  ",
        f"Catalog SHA-256: `{_sha256(catalog.raw)}`  ",
        f"Entries mirrored: {len(catalog.entries)}  ",
        f"Images: {upstream_images} upstream ({published_images} published across skins/ and skins/community/)",
        "",
        "| Skin | Type | Creator | License | UHD | Source |",
        "| --- | --- | --- | --- | --- | --- |",
    ]
    for record in manifest["skins"]:
        standard = record["standard"]
        name = record["name"].replace("|", "\\|")
        creator = (record.get("creator") or "—").replace("|", "\\|")
        license_label = (record.get("license") or "unknown").replace("|", "\\|")
        lines.append(
            f"| {name} | {record['type']} | {creator} | {license_label} | "
            f"{'yes' if record.get('uhd') else 'no'} | <{standard['url']}> |"
        )
    lines += [
        "",
        "The license column reproduces the label from the DDNet catalog. It is not a",
        "license grant from this repository, and this repository does not relicense",
        "any skin. Consult the DDNet skin database and the original creator before",
        "reusing an image outside the game.",
        "",
    ]
    return "\n".join(lines)


def _manifest_document(catalog: Catalog, skins: list[dict]) -> dict:
    return {
        "schema_version": SCHEMA_VERSION,
        "source_base": catalog.source_base,
        "catalog_url": catalog.catalog_url,
        "catalog_sha256": _sha256(catalog.raw),
        "upstream_version": catalog.upstream_version,
        "note": "Mirror of the official DDNet skin database. License labels are copied from the catalog; they are not a grant from this repository.",
        "skins": skins,
    }


def _download_one(url: str, allow_http: bool, previous: dict | None) -> Fetched:
    """Fetch one PNG, conditionally when a previous record carries validators."""
    fetched = _fetch(
        url,
        allow_http=allow_http,
        etag=(previous or {}).get("etag"),
        last_modified=(previous or {}).get("last_modified"),
    )
    if fetched.data is not None:
        validate_png(fetched.data, url)
    return fetched


def _default_log(message: str) -> None:
    """Print and flush, so a long sync is observable when redirected to a file."""
    print(message, flush=True)


def sync(
    mirror_dir: Path,
    pages_public_dir: Path,
    source_base: str = DEFAULT_SOURCE_BASE,
    allow_http: bool = False,
    workers: int = MAX_WORKERS,
    log=_default_log,
) -> SyncResult:
    """Refresh the mirror; raise SyncError before touching published files.

    `mirror_dir` holds the metadata (`manifest.json`, the raw catalog and the
    license table); `pages_public_dir` is the site root that must contain the
    PNG tree under `skins/`.
    """
    _check_scheme(source_base, allow_http)
    if not source_base.endswith("/"):
        source_base += "/"
    catalog_url = source_base + CATALOG_NAME
    log(f"catalog: {catalog_url}")
    catalog_response = _fetch(catalog_url, allow_http=allow_http)
    if catalog_response.data is None:  # pragma: no cover - no validators sent
        raise SyncError(f"{catalog_url}: unexpected empty catalog response")
    payload = catalog_response.data
    catalog = parse_catalog(payload, catalog_url, source_base)
    log(
        f"catalog: {len(catalog.entries)} mirrored entries, "
        f"version {catalog.upstream_version or 'unspecified'}, {len(payload)} bytes"
    )

    previous = load_previous_manifest(mirror_dir)
    previous_by_path = previous_images(previous)

    jobs: list[tuple[str, str]] = []  # (url, site relative path)
    for entry in catalog.entries:
        for relative, url in png_urls(catalog, entry).items():
            jobs.append((url, relative))

    staged: dict[str, bytes] = {}
    validators: dict[str, tuple[str | None, str | None]] = {}
    records: dict[str, dict] = {}
    result = SyncResult(mirror_dir=mirror_dir, catalog_sha256=_sha256(catalog.raw))

    def fetch_one(job: tuple[str, str]) -> tuple[str, str, Fetched, str]:
        """Fetch one image and say how its stored copy is about to change.

        The returned mode is one of:

        * `revalidate` - a published copy matching the previous manifest exists,
          so the request is conditional and a 304 keeps it as it is;
        * `restore` - the catalog lists the image but the site has no copy, so it
          must be downloaded and reported as added;
        * `replace` - a file exists but is not the published one (hand edited,
          truncated checkout), so the body is required and it is an update.
        """
        url, relative = job
        local = pages_public_dir / "skins" / relative
        prior = previous_by_path.get(relative)
        local_bytes = local.read_bytes() if local.is_file() else None
        if local_bytes is not None and prior is not None and prior.get("sha256") == _sha256(local_bytes):
            return relative, url, _download_one(url, allow_http, prior), "revalidate"
        # No conditional request here: a 304 would name a copy we do not have.
        fetched = _download_one(url, allow_http, None)
        if fetched.data is None:  # pragma: no cover - no validators were sent
            raise SyncError(f"{url}: server answered 304 to an unconditional request")
        return relative, url, fetched, "restore" if local_bytes is None else "replace"

    worker_count = max(1, min(workers, MAX_WORKERS))
    log(f"fetch plan: {len(jobs)} images, {worker_count} workers")
    with concurrent.futures.ThreadPoolExecutor(max_workers=worker_count) as pool:
        futures = {pool.submit(fetch_one, job): job for job in jobs}
        done = 0
        try:
            for future in concurrent.futures.as_completed(futures):
                relative, url, fetched, mode = future.result()
                done += 1
                if done % PROGRESS_EVERY == 0 or done == len(futures):
                    log(
                        f"progress: {done}/{len(futures)} checked, "
                        f"{len(result.unchanged)} unchanged, {len(staged)} fetched, "
                        f"{result.downloaded_bytes} bytes"
                    )
                validators[relative] = (fetched.etag, fetched.last_modified)
                prior = previous_by_path.get(relative)
                data = fetched.data
                if mode == "revalidate":
                    if data is None:
                        # 304: the published copy is still the upstream one. The
                        # hash comparison in `check_mirror` re-verifies the bytes
                        # after the sync, so a stale manifest cannot hide a change.
                        result.unchanged.append(relative)
                        continue
                    if prior is not None and prior.get("sha256") == _sha256(data):
                        # Re-sent body, identical bytes: keep it out of the commit.
                        result.unchanged.append(relative)
                        continue
                if data is None:  # pragma: no cover - guarded in fetch_one
                    raise SyncError(f"{url}: empty response for {relative}")
                staged[relative] = data
                result.downloaded_bytes += len(data)
                if mode == "restore" or prior is None:
                    result.added.append(relative)
                else:
                    result.updated.append(relative)
        except BaseException:
            for future in futures:
                future.cancel()
            raise

    # Manifest records preserve catalog order and the catalog's own labels.
    for entry in catalog.entries:
        urls = png_urls(catalog, entry)
        paths = list(urls.items())
        standard_relative, standard_url = paths[0]
        standard_data = staged.get(standard_relative)
        if standard_data is None:
            standard_data = (pages_public_dir / "skins" / standard_relative).read_bytes()
        record = {
            "name": entry.name,
            "type": entry.type,
            "creator": entry.creator,
            "license": entry.license,
            "skinpack": entry.skinpack,
            "date": entry.date,
            "gameversion": entry.gameversion,
            "standard": {
                "path": standard_relative,
                "url": standard_url,
                "bytes": len(standard_data),
                "sha256": _sha256(standard_data),
                "etag": validators.get(standard_relative, (None, None))[0],
                "last_modified": validators.get(standard_relative, (None, None))[1],
            },
        }
        if entry.uhd:
            uhd_relative, uhd_url = paths[1]
            uhd_data = staged.get(uhd_relative)
            if uhd_data is None:
                uhd_data = (pages_public_dir / "skins" / uhd_relative).read_bytes()
            record["uhd"] = {
                "path": uhd_relative,
                "url": uhd_url,
                "bytes": len(uhd_data),
                "sha256": _sha256(uhd_data),
                "etag": validators.get(uhd_relative, (None, None))[0],
                "last_modified": validators.get(uhd_relative, (None, None))[1],
            }
        records[standard_relative] = record

    records_list = list(records.values())
    mirrors = cross_category_mirrors(records_list)
    expected_paths = {relative for _, relative in jobs} | set(mirrors)

    # Publish every entry into both skin roots locally from the verified bytes.
    # No extra HTTP request is made for these copies: the primary image is
    # already upstream-verified (or matches the previous manifest via 304).
    for dest_relative, (src_relative, digest) in mirrors.items():
        dest_path = pages_public_dir / "skins" / dest_relative
        if dest_path.is_file() and _sha256(dest_path.read_bytes()) == digest:
            result.unchanged.append(dest_relative)
            continue
        data = staged.get(src_relative)
        if data is None:
            data = (pages_public_dir / "skins" / src_relative).read_bytes()
        staged[dest_relative] = data
        if dest_path.is_file():
            result.updated.append(dest_relative)
        else:
            result.added.append(dest_relative)

    manifest = _manifest_document(catalog, records_list)
    # Anything the previous manifest published that the new catalog no longer
    # lists is removed, including cross-category copies of removed entries.
    # Files outside that managed set (`ddz1_*` card art, anything a human
    # added) are never candidates.
    managed = managed_paths(previous) | set(staged)
    removed = {path for path in managed if path not in expected_paths and (pages_public_dir / "skins" / path).is_file()}
    result.removed = sorted(removed)

    # Publish only after every image verified. Files outside the managed set
    # (`ddz1_*` card art, anything a human added) are never candidates.
    for relative, data in staged.items():
        _write_atomic(pages_public_dir / "skins" / relative, data)
    for relative in removed:
        (pages_public_dir / "skins" / relative).unlink()
    _write_atomic(mirror_dir / RAW_CATALOG_NAME, catalog.raw)
    _write_atomic(mirror_dir / MANIFEST_NAME, json.dumps(manifest, ensure_ascii=False, indent=2, sort_keys=True).encode("utf-8") + b"\n")
    _write_atomic(mirror_dir / LICENSES_NAME, _licenses_markdown(catalog, manifest).encode("utf-8"))
    result.catalog_sha256 = _sha256(catalog.raw)
    log(
        f"mirror: {len(records)} skins, {len(expected_paths)} published images "
        f"({len(jobs)} upstream + {len(mirrors)} cross-category copies), "
        f"{len(result.added)} added, {len(result.updated)} updated, {len(result.removed)} removed, "
        f"{len(result.unchanged)} unchanged, {result.downloaded_bytes} bytes downloaded"
    )
    return result


def check_mirror(pages_public_dir: Path, mirror_dir: Path) -> None:
    """Verify the published tree against the manifest.

    Used by the site check and by the scheduled workflow before committing, so a
    half-written or hand-edited mirror cannot pass as a complete one.
    """
    manifest_path = mirror_dir / MANIFEST_NAME
    if not manifest_path.is_file():
        raise SyncError(f"{manifest_path}: missing mirror manifest")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    records = manifest.get("skins")
    if not isinstance(records, list) or not records:
        raise SyncError(f"{manifest_path}: has no skin records")
    leaked = sorted({str(record.get("type")) for record in records if record.get("type") not in ALLOWED_TYPES})
    if leaked:
        raise SyncError(f"{manifest_path}: mirror contains types outside {ALLOWED_TYPES}: {leaked}")
    expected: dict[str, str] = {}
    for record in records:
        for key in ("standard", "uhd"):
            item = record.get(key)
            if not isinstance(item, dict):
                continue
            relative = item.get("path")
            digest = item.get("sha256")
            if not isinstance(relative, str) or not isinstance(digest, str):
                raise SyncError(f"{manifest_path}: malformed {key} record")
            expected[relative] = digest
    for dest_relative, (_, digest) in cross_category_mirrors(records).items():
        if dest_relative in expected:
            raise SyncError(f"{manifest_path}: cross-category mirror collides with {dest_relative}")
        expected[dest_relative] = digest
    problems: list[str] = []
    for relative, digest in sorted(expected.items()):
        path = pages_public_dir / "skins" / relative
        if not path.is_file():
            problems.append(f"missing {relative}")
            continue
        actual = _sha256(path.read_bytes())
        if actual != digest:
            problems.append(f"{relative} is {actual}, manifest says {digest}")
    if problems:
        raise SyncError(f"{pages_public_dir}/skins does not match the mirror manifest: {problems[:8]}")
    if (mirror_dir / RAW_CATALOG_NAME).is_file():
        raw_sha = _sha256((mirror_dir / RAW_CATALOG_NAME).read_bytes())
        if manifest.get("catalog_sha256") and raw_sha != manifest["catalog_sha256"]:
            raise SyncError(f"{mirror_dir}/{RAW_CATALOG_NAME} does not match manifest catalog_sha256")
    upstream_images = sum(1 for record in records for key in ("standard", "uhd") if isinstance(record.get(key), dict))
    print(
        f"mirror: {len(expected)} images ({upstream_images} upstream + "
        f"{len(expected) - upstream_images} cross-category copies) across {len(records)} catalog entries verified"
    )


def materialize_local_mirrors(pages_public_dir: Path, mirror_dir: Path, log=_default_log) -> SyncResult:
    """Write missing cross-category copies offline from the existing manifest.

    Every primary image is checked against its manifest SHA-256 before anything
    is written, so a corrupt or incomplete primary tree cannot be propagated
    into the other root. No network access is performed.
    """
    manifest_path = mirror_dir / MANIFEST_NAME
    if not manifest_path.is_file():
        raise SyncError(f"{manifest_path}: missing mirror manifest")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    records = manifest.get("skins")
    if not isinstance(records, list) or not records:
        raise SyncError(f"{manifest_path}: has no skin records")
    leaked = sorted({str(record.get("type")) for record in records if record.get("type") not in ALLOWED_TYPES})
    if leaked:
        raise SyncError(f"{manifest_path}: mirror contains types outside {ALLOWED_TYPES}: {leaked}")

    primary: dict[str, str] = {}
    for record in records:
        for key in ("standard", "uhd"):
            item = record.get(key)
            if not isinstance(item, dict):
                continue
            relative = item.get("path")
            digest = item.get("sha256")
            if not isinstance(relative, str) or not isinstance(digest, str):
                raise SyncError(f"{manifest_path}: malformed {key} record")
            primary[relative] = digest

    skins_root = pages_public_dir / "skins"
    problems: list[str] = []
    for relative, digest in sorted(primary.items()):
        path = skins_root / relative
        if not path.is_file():
            problems.append(f"missing primary {relative}")
            continue
        actual = _sha256(path.read_bytes())
        if actual != digest:
            problems.append(f"primary {relative} is {actual}, manifest says {digest}")
    if problems:
        raise SyncError(f"{skins_root} does not match the mirror manifest: {problems[:8]}")

    mirrors = cross_category_mirrors(records)
    result = SyncResult(mirror_dir=mirror_dir, catalog_sha256=str(manifest.get("catalog_sha256", "")))
    staged: dict[str, bytes] = {}
    for dest_relative, (src_relative, digest) in mirrors.items():
        dest_path = skins_root / dest_relative
        if dest_path.is_file() and _sha256(dest_path.read_bytes()) == digest:
            result.unchanged.append(dest_relative)
            continue
        data = (skins_root / src_relative).read_bytes()
        if _sha256(data) != digest:
            raise SyncError(f"{skins_root / src_relative}: changed while mirroring to {dest_relative}")
        staged[dest_relative] = data
        if dest_path.is_file():
            result.updated.append(dest_relative)
        else:
            result.added.append(dest_relative)

    for relative, data in staged.items():
        _write_atomic(skins_root / relative, data)

    raw_path = mirror_dir / RAW_CATALOG_NAME
    if raw_path.is_file():
        raw = raw_path.read_bytes()
        raw_sha = _sha256(raw)
        if manifest.get("catalog_sha256") and raw_sha != manifest["catalog_sha256"]:
            raise SyncError(f"{raw_path} does not match manifest catalog_sha256")
        catalog = parse_catalog(raw, str(manifest.get("catalog_url", "")), str(manifest.get("source_base", DEFAULT_SOURCE_BASE)))
        _write_atomic(mirror_dir / LICENSES_NAME, _licenses_markdown(catalog, manifest).encode("utf-8"))

    log(
        f"local mirror: {len(mirrors)} cross-category copies across {len(records)} entries, "
        f"{len(result.added)} added, {len(result.updated)} updated, {len(result.unchanged)} unchanged"
    )
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mirror-dir", default=DEFAULT_MIRROR_DIR, help="directory for the mirror metadata")
    parser.add_argument("--pages-public-dir", default=DEFAULT_PAGES_PUBLIC_DIR, help="site root that owns skins/")
    parser.add_argument("--source-base", default=DEFAULT_SOURCE_BASE, help="catalog and image base URL, with trailing slash")
    parser.add_argument("--allow-http", action="store_true", help="accept a plain http source (local fixtures only)")
    parser.add_argument("--workers", type=int, default=MAX_WORKERS, help=f"parallel downloads, at most {MAX_WORKERS}")
    parser.add_argument("--check-only", action="store_true", help="verify the existing mirror, download nothing")
    parser.add_argument(
        "--sync-local-copies",
        action="store_true",
        help="materialize missing/outdated cross-category mirror copies offline from the existing manifest",
    )
    args = parser.parse_args()

    mirror_dir = Path(args.mirror_dir)
    pages_public_dir = Path(args.pages_public_dir)
    try:
        if args.check_only and args.sync_local_copies:
            raise SyncError("--check-only and --sync-local-copies cannot be combined")
        if args.check_only:
            check_mirror(pages_public_dir, mirror_dir)
            return 0
        if args.sync_local_copies:
            materialize_local_mirrors(pages_public_dir, mirror_dir)
            return 0
        sync(
            mirror_dir=mirror_dir,
            pages_public_dir=pages_public_dir,
            source_base=args.source_base,
            allow_http=args.allow_http,
            workers=args.workers,
        )
    except SyncError as error:
        print(f"skin mirror failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
