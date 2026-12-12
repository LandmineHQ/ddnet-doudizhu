"""Draw a geometry preview of the generated map quads.

This is not a client rendering: it re-reads the quad payloads from the datafile
and fills each quad with the average of its four corner colours, in painter
order, so the layout and colour composition can be judged without a GPU.
Axes are world units; the camera is not simulated.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Polygon

MAP_WIDTH = 352
MAP_HEIGHT = 100
QUAD_BYTES = 152
HEADER_SIZE = 4 + 8 * 4
FIXED_ONE = 1 << 10
INT_FORMAT = "<i" if sys.byteorder == "little" else ">i"
HEADER_INT_FORMAT = "<8i" if sys.byteorder == "little" else ">8i"


def read_map(path: Path):
	blob = path.read_bytes()
	(
		version,
		size,
		swaplen,
		num_types,
		num_items,
		num_data,
		item_size,
		data_size,
	) = struct.unpack(HEADER_INT_FORMAT, blob[4:HEADER_SIZE])
	pos = HEADER_SIZE + num_types * 12
	item_offsets = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_items)]
	pos += 4 * num_items
	data_offsets = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_data)]
	pos += 4 * num_data
	data_sizes = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_data)]
	pos += 4 * num_data
	item_start = pos
	items = {}
	for offset in item_offsets:
		type_and_id, payload_size = struct.unpack(INT_FORMAT[0] + "Ii", blob[item_start + offset:item_start + offset + 8])
		payload = blob[item_start + offset + 8:item_start + offset + 8 + payload_size]
		items[((type_and_id >> 16) & 0xFFFF, type_and_id & 0xFFFF)] = payload
	data_start = len(blob) - data_size
	quads = zlib.decompress(blob[data_start + data_offsets[1]:data_start + data_offsets[1] + data_sizes[1]])
	tiles = zlib.decompress(blob[data_start + data_offsets[0]:data_start + data_offsets[0] + data_sizes[0]])
	return quads, tiles, items


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--map", required=True)
	parser.add_argument("--out", required=True)
	args = parser.parse_args()

	quads, tiles, _ = read_map(Path(args.map))
	count = len(quads) // QUAD_BYTES
	fig, axes = plt.subplots(1, 2, figsize=(22, 6), dpi=110)

	ax = axes[0]
	for quad_id in range(count):
		values = struct.unpack(INT_FORMAT[0] + "38i", quads[quad_id * QUAD_BYTES:(quad_id + 1) * QUAD_BYTES])
		points = [((values[2 * i] / FIXED_ONE), (values[2 * i + 1] / FIXED_ONE)) for i in range(4)]
		colours = [tuple(values[10 + 4 * i:14 + 4 * i]) for i in range(4)]
		alpha = sum(c[3] for c in colours) / 4.0 / 255.0
		rgb = tuple(sum(c[channel] for c in colours) / 4.0 / 255.0 for channel in range(3))
		ax.add_patch(Polygon(points, closed=True, facecolor=rgb, edgecolor="none", alpha=max(0.05, alpha)))
	ax.set_xlim(-5632, 5632)
	ax.set_ylim(2176, -1024)
	ax.set_aspect("equal")
	ax.set_facecolor("#101014")
	ax.set_title(f"{count} quads, world coordinates")
	for x in (-4096, 0, 4096):
		ax.axvline(x, color="#ff3366", lw=0.8, ls="--", alpha=0.8)
		ax.plot([x], [0], marker="o", color="#ff3366", ms=5)
	ax.grid(color="#ffffff", alpha=0.08, lw=0.5)

	ax = axes[1]
	ax.imshow(
		[[tiles[(y * MAP_WIDTH + x) * 4] for x in range(MAP_WIDTH)] for y in range(MAP_HEIGHT)],
		cmap="viridis", interpolation="nearest",
		extent=(-5632 - 16, 5632 + 16, 2176 + 16, -1024 - 16),
	)
	ax.set_aspect("equal")
	ax.set_title("game layer tiles (0 air, 1 border, 192 spawn)")
	for x in (-4096, 0, 4096):
		ax.axvline(x, color="#ff3366", lw=0.8, ls="--", alpha=0.8)

	fig.tight_layout()
	fig.savefig(args.out)
	print(f"wrote {args.out}")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
