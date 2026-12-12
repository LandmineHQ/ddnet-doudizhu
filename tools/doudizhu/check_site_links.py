"""Check every internal reference of a built site with a base prefix.

VitePress rewrites its own links, but a hand written Markdown link or an image
path under `public/` can still point at something that was never published. This
walks the HTML the build produced and resolves every reference that carries the
base prefix against the dist tree.

Usage:
    python tools/doudizhu/check_site_links.py --dist docs/.vitepress/dist --base /ddnet-doudizhu/
"""

import argparse
import pathlib
import re
import sys

HREF = re.compile(r'(?:href|src)="([^"]+)"')


class CheckError(Exception):
    """The built site cannot be checked, or does not match its sources."""

def resolve(dist: pathlib.Path, base: str, url: str) -> pathlib.Path | None:
    if not url.startswith(base):
        return None
    rel = url[len(base):].split("#", 1)[0].split("?", 1)[0]
    if rel == "":
        rel = "index.html"
    target = dist / rel
    if target.is_dir():
        target = target / "index.html"
    elif target.suffix == "":
        candidate = target.with_suffix(".html")
        target = candidate if candidate.exists() else target / "index.html"
    return target


def check(dist: pathlib.Path, base: str) -> list[tuple[str, str]]:
    broken = []
    checked = 0
    for html in sorted(dist.rglob("*.html")):
        text = html.read_text(encoding="utf-8")
        for url in HREF.findall(text):
            if not url.startswith(base):
                continue
            checked += 1
            if url.startswith(base + "assets/") and any(token in url for token in ("@", "?")):
                # Vite emits hashed asset names that the browser resolves itself.
                continue
            target = resolve(dist, base, url)
            if target is not None and not target.exists():
                broken.append((str(html.relative_to(dist)), url))
    if checked == 0:
        # A wrong --base matches nothing and would otherwise pass silently. The
        # built site always references its own assets, so zero matches means the
        # base does not describe this build.
        raise CheckError(f"no reference in {dist} starts with {base!r}; the base is wrong or the site was built for another one")
    return broken


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dist", required=True)
    parser.add_argument("--base", default="/ddnet-doudizhu/")
    args = parser.parse_args()
    if not args.base.endswith("/"):
        args.base += "/"
    try:
        broken = check(pathlib.Path(args.dist), args.base)
    except CheckError as error:
        print(f"link check failed: {error}", file=sys.stderr)
        return 1
    for page, url in broken:
        print(f"{page}: {url}", file=sys.stderr)
    print(f"{len(broken)} broken reference(s)")
    return 1 if broken else 0


if __name__ == "__main__":
    raise SystemExit(main())
