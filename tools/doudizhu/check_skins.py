"""Compare the skin files in a directory against the server resource manifest.

The manifest lives in src/game/server/doudizhu/resources.{h,cpp}; this script
re-derives the same list from the C++ source instead of duplicating it, so a
mismatch between the generator and the server shows up as a non-zero exit code.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

RANK_KEYS = ("3", "4", "5", "6", "7", "8", "9", "10", "j", "q", "k", "a", "2")
SUIT_KEYS = ("s", "h", "c", "d")


def manifest(source: Path) -> list[str]:
	text = source.read_text(encoding="utf8")
	block = re.search(r"s_apButtonLabels\[\]\s*=\s*\{(.*?)\};", text, re.S)
	if block is None:
		raise SystemExit(f"no s_apButtonLabels in {source}")
	labels = re.findall(r'"([a-z0-9_]+)"', block.group(1))
	names = [f"ddz1_{rank}{suit}" for suit in SUIT_KEYS for rank in RANK_KEYS]
	items = re.search(r"s_apSharedItemNames\[\]\s*=\s*\{(.*?)\};", text, re.S)
	item_names = re.findall(r'"([a-z0-9_]+)"', items.group(1)) if items else []
	names += ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_transparent", "ddz1_button"]
	names += item_names
	names += [f"ddz1_button_{label}" for label in labels]
	names += [f"ddz1_button_zh_{label}" for label in labels]
	return names


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--skins", required=True, help="directory holding the ddz1_*.png files")
	parser.add_argument(
		"--source",
		default="src/game/server/doudizhu/resources.cpp",
		help="resource manifest source",
	)
	args = parser.parse_args()

	expected = manifest(Path(args.source))
	directory = Path(args.skins)
	found = sorted(path.stem for path in directory.glob("ddz1_*.png"))
	print(f"manifest {len(expected)} entries, {directory} has {len(found)} ddz1 PNGs")
	missing = sorted(set(expected) - set(found))
	extra = sorted(set(found) - set(expected))
	for name in missing:
		print(f"missing {name}")
	for name in extra:
		print(f"unexpected {name}")
	if len(set(expected)) != len(expected):
		print("manifest has duplicate names")
		return 2
	if missing or extra:
		return 1
	print("skin directory matches the manifest")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
