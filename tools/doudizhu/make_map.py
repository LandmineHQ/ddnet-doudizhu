#!/usr/bin/env python3
"""Generate the five region Dou Dizhu map, `data/maps/doudizhu.map`.

Why this exists
---------------
The controller keeps five views that never share a screen: the skin resource
room, the lobby with its thumbnail table, the playing table, the card code
room that gates the lobby, and the entry language selection room. Each view
has its own world anchor (src/game/server/doudizhu/regions.h):

    RESOURCE_ORIGIN     = (1536, 1024)
    LOBBY_ORIGIN        = (5632, 1024)
    TABLE_ORIGIN        = (9728, 1024)
    VERIFICATION_ORIGIN = (13824, 1024)
    LANGUAGE_ORIGIN     = (17920, 1024)

The client always draws the local tee in the centre of the screen, so the room
a client sees is decided by where its character stands. The map therefore has
to hold five rooms, far enough apart that no projected object of one room can
be mistaken for an object of another, and each room has to be empty around its
anchor: every projected card, button and avatar is placed there by the server
and would otherwise be hidden behind terrain.

A single map has exactly one collision grid: `CCollision::Init` takes the one
layer that carries `TILESLAYERFLAG_GAME` and clamps every coordinate to it
(src/game/collision.cpp:51-58, :311-322). Four separate tile grids are
therefore not an option; all five rooms live in one 608x100 grid, and the
decoration is drawn as untextured quads in a background layer.

Layout
------
    world x:  0 ...................................................... 15360
              [ resource ][ gap ][ lobby ][ gap ][ table ][ gap ][ code ]

Each room is 2432 world units wide (38 tiles) and centred on its anchor. The
gaps between the rooms are air, so a room boundary is visible as the edge of
the quad decoration rather than as a wall.

Tile / world mapping. `CCollision::GetTile` and `GetPureMapIndex` divide a world
position by the tile size directly and clamp the result to the map bounds
(src/game/collision.cpp:311-322, :833-838), so the runtime index carries no
offset and the map has to be written the same way:

    tile_x = floor(world_x / 32)
    tile_y = floor(world_y / 32)

which puts the five anchors at tiles (48, 32), (176, 32), (304, 32),
(432, 32) and (560, 32), and the room interiors inside tiles 10..597. Every origin is positive
on purpose: a room at a negative world x would read the tile of its column
0/32 = 0, the solid border, and its character could not move at all.

Layer order and parallax
-----------------------
`CMapRenderer` walks groups in order, stops the background pass at the first
game layer and skips everything before it in the foreground pass
(src/game/map/map_renderer.cpp:48-63). The decorative quad group therefore comes
first and the single game layer group second.

Both groups use offset (0,0) and parallax (100,100). This is not cosmetic:
`CLayers::Init` overwrites the game group with exactly those values
(src/game/layers.cpp:35-46), and `IGraphics::MapScreenToWorld` multiplies the
camera centre by parallax/100 (src/engine/graphics.cpp:31-48). A group with
parallax 0 would pin its quads to the world origin, so the decoration of a room
placed far from (0,0) would be off screen. A plain world coordinate quad layer
is a 100/100 group with zero offset, and that is what this file writes.

Texture-less quads
------------------
`m_Image = -1` makes a layer untextured; the renderer takes the vertex colours
from `m_aColors` and the positions from `m_aPoints`
(src/game/map/render_layer.cpp:1172-1183). The map embeds no images, which keeps
it small and avoids depending on external assets. The game layer is untextured
too, so its tiles are invisible and only serve collision and spawn lookup.

Why Python instead of a C++ tool
--------------------------------
`src/tools/dummy_map.cpp` shows how to build a map with `CDataFileWriter`, but
both build directories here are configured with `TOOLS=OFF`. The on-disk format
is small and fully specified by `CDataFileWriter::Finish`
(src/engine/shared/datafile.cpp:1221-1361), so writing the bytes directly keeps
`CMakeLists.txt` untouched.

Format notes
------------
* Header is `DATA` followed by eight 32 bit integers.
* Integer endianness is the host's. `SwapEndianInPlace` only swaps on big endian
  builds (src/engine/shared/datafile.cpp:30-35), and the writer and reader use
  the same helper, so a file written on a little endian host is little endian.
* Section order: header, item types (`type, start, num`), item offsets, data
  offsets, data uncompressed sizes, items (`type_and_id, size` + payload), data.
* Tile data is a byte array, four bytes per cell, and is never byte swapped.
* Quad data is a `CQuad` array and *is* byte swapped through `AddDataSwapped`
  (src/game/editor/mapitems/map_io.cpp:301).
* Item type numbers come from src/game/mapitems.h:27-34.

`CQuad` (src/game/mapitems.h:336-348) is 152 bytes:

  CPoint m_aPoints[5]      5 * 2 * int32 = 40   (0=TL, 1=TR, 2=BL, 3=BR, 4=centre)
  CColor m_aColors[4]      4 * 4 * int32 = 64   (one RGBA per corner, same order)
  CPoint m_aTexcoords[4]   4 * 2 * int32 = 32
  int m_PosEnv, m_PosEnvOffset, m_ColorEnv, m_ColorEnvOffset = 16

Coordinates and texture coordinates are 22.10 fixed point.
"""

from __future__ import annotations

import argparse
import hashlib
import math
import shutil
import struct
import sys
import zlib
from pathlib import Path

# src/game/mapitems.h:27-34
MAPITEMTYPE_VERSION = 0
MAPITEMTYPE_ENVELOPE = 3
MAPITEMTYPE_GROUP = 4
MAPITEMTYPE_LAYER = 5
MAPITEMTYPE_ENVPOINTS = 6
MAPITEMTYPE_SOUND = 7

# src/game/mapitems.h:12-23
LAYERTYPE_TILES = 2
LAYERTYPE_QUADS = 3
LAYERTYPE_SOUNDS = 10

# src/game/mapitems.h:619-624, CSoundShape::SHAPE_RECTANGLE
SOUND_SHAPE_RECTANGLE = 0

# src/game/mapitems.h:253, the client loads at most this many sound items.
MAX_MAPSOUNDS = 64

# Sizes of the three structures this file writes, so a mismatch is a clear error
# instead of a silently mis-shaped item.
SOUND_ITEM_BYTES = 5 * 4  # CMapItemSound
SOUND_LAYER_BYTES = 10 * 4  # CMapItemLayerSounds
SOUND_SOURCE_BYTES = 13 * 4  # CSoundSource
ENVELOPE_ITEM_BYTES = 13 * 4  # CMapItemEnvelope, the v2 struct
ENVPOINT_BYTES = 6 * 4  # CEnvPoint

# src/game/mapitems.h:40-49
CURVETYPE_STEP = 0
CURVETYPE_SMOOTH = 4

# src/game/mapitems.h:241-249
TILESLAYERFLAG_GAME = 1 << 0

# src/game/mapitems.h:120-128
TILE_AIR = 0
TILE_SOLID = 1

# src/game/mapitems.h:56, :117
ENTITY_SPAWN = 1
ENTITY_OFFSET = 255 - 16 * 4
SPAWN_TILE_INDEX = ENTITY_OFFSET + ENTITY_SPAWN  # 192

# CQuad is five 2D points, four RGBA corners, four 2D texture coordinates and
# four envelope integers: (5 * 2 + 4 * 4 + 4 * 2 + 4) ints * 4 bytes = 152.
QUAD_BYTES = (5 * 2 + 4 * 4 + 4 * 2 + 4) * 4

# CMapItemLayerQuads, src/game/mapitems.h:484-495: three CMapItemLayer ints,
# m_Version, m_NumQuads, m_Data, m_Image and m_aName[3] = 10 ints = 40 bytes.
QUAD_LAYER_BYTES = 10 * 4

# CMapItemLayerTilemap, src/game/mapitems.h:478-488: the 15 ints of
# CMapItemLayerTilemap_v2, m_aName[3] from the Teeworlds v3 extension and the
# five DDRace physics indices = 23 ints = 92 bytes. The name precedes the
# physics indices because of the inheritance chain v2 -> v3 -> DDRace.
TILE_LAYER_BYTES = 23 * 4

# Quad coordinates and texture coordinates are 32 bit fixed point with 10
# fractional bits, converted with fx2f / f2fx (src/game/map/render_layer.cpp).
FIXED_ONE = 1 << 10

# The collision grid. 608 tiles span 19456 world units, 100 tiles span 3200. The
# grid starts at the world origin, because `CCollision` divides a world position
# by the tile size without applying an offset: the generator cannot shift it.
MAP_WIDTH = 608
MAP_HEIGHT = 100
TILE_SIZE = 32
WORLD_LEFT = 0.0
WORLD_TOP = 0.0

# One room per view of the controller, in the order regions.h declares them.
# `half_width` is the outer edge of the quad decoration; the tile rectangle is
# derived from it so the checker can verify both against the same numbers.
REGION_Y = 1024.0
REGIONS = (
	{"name": "resource", "origin": (1536.0, REGION_Y), "half_width": 1216.0},
	{"name": "lobby", "origin": (5632.0, REGION_Y), "half_width": 1216.0},
	{"name": "table", "origin": (9728.0, REGION_Y), "half_width": 1216.0},
	{"name": "verification", "origin": (13824.0, REGION_Y), "half_width": 1216.0},
	{"name": "language", "origin": (17920.0, REGION_Y), "half_width": 1216.0},
)

# World bounds of the tile grid, inset by the one tile solid border.
ROOM_TOP = WORLD_TOP + TILE_SIZE
ROOM_BOTTOM = WORLD_TOP + (MAP_HEIGHT - 1) * TILE_SIZE

# ---------------------------------------------------------------------------
# Audio. The names and their order are the contract with the controller: the
# item id of a sound is its index here, and `src/game/server/doudizhu/sound.h`
# declares the same list in the same order (checked by test_audio.py). The files
# themselves are rendered by `tools/doudizhu/generate_audio.py` from the score in
# that script; this file only embeds what is already on disk, so a build never
# needs an audio encoder.
# ---------------------------------------------------------------------------
SOUND_MANIFEST = (
	"bgm_calm",
	"bgm_lobby",
	"bgm_table",
	"bgm_calm_midi",
	"bgm_lobby_midi",
	"bgm_table_midi",
	"ui_click",
	"card_select",
	"card_deselect",
	"ui_invalid",
	"room_ready",
	"seat_join",
	"seat_leave",
	"deal_shuffle",
	"bid_1",
	"bid_2",
	"bid_3",
	"bid_pass",
	"rob_landlord",
	"double_stake",
	"play_card",
	"play_pass",
	"play_straight",
	"play_airplane",
	"play_bomb",
	"play_rocket",
	"turn_yours",
	"timer_tick",
	"spring_accent",
	"result_win",
	"result_lose",
)
assert len(SOUND_MANIFEST) <= MAX_MAPSOUNDS, "the client cannot load that many sounds"

# The sound files are data, not build output: the release carries them inside the
# map, and the renderer is only rerun when the score changes.
SOUND_DIR = Path(__file__).resolve().parents[2] / "data" / "sounds" / "doudizhu"

# Room background music. Each source is a loop pinned to one room anchor, and
# the rectangle is the room's own box widened by 400 units of aim offset. The
# important numbers are the two bounds: the box has to cover the whole walkable
# room plus the furthest the camera can be pushed by the cursor, and it has to
# stay inside the gap to the next room, because the client's positional falloff
# is a hard cut at the rectangle edge (sound.cpp:119-160). A 3600 wide box at a
# room 4096 apart leaves 496 units of silence between two rooms.
SOUND_RECT_WIDTH = 3600.0
SOUND_RECT_HEIGHT = 3200.0
# The room music alternates between two arrangements of the same room: the remix
# tracks and their General MIDI counterparts. Both sit on the room anchor; which
# one is audible is decided by a `m_SoundEnv` on the source, not by the
# controller. Two envelopes, one per track set, run on a 90 second cycle with a
# 2 second crossfade, so each arrangement gets 45 seconds and the pair sums to
# exactly 1.0 at every instant. That is what makes the alternation a crossfade
# rather than a cut, and it costs no packets and no extra sound layer per room.
BGM_CYCLE_MS = 90000
BGM_SLOT_MS = 45000
BGM_CROSSFADE_MS = 2000

# (envelope name, five values). The curve type of a point shapes the segment that
# starts at it, so the hold points carry STEP and the fade points carry SMOOTH.
# Both envelopes use the same curve types and complementary values, which is
# what keeps them summing to one sample for sample.
BGM_ENVELOPES = (
	("BGM Remix", (1.0, 1.0, 0.0, 0.0, 1.0)),
	("BGM Midi", (0.0, 0.0, 1.0, 1.0, 0.0)),
)
BGM_ENV_TIMES = (
	0,
	BGM_SLOT_MS - BGM_CROSSFADE_MS,
	BGM_SLOT_MS,
	BGM_CYCLE_MS - BGM_CROSSFADE_MS,
	BGM_CYCLE_MS,
)
BGM_ENV_CURVES = (
	CURVETYPE_STEP,
	CURVETYPE_SMOOTH,
	CURVETYPE_STEP,
	CURVETYPE_SMOOTH,
	CURVETYPE_STEP,
)

BGM_LAYERS = (
	# (layer name, sound index, sound envelope, region names it covers)
	("BGM Calm", 0, 0, ("resource", "verification", "language")),
	("BGM Lobby", 1, 0, ("lobby",)),
	("BGM Table", 2, 0, ("table",)),
	("Calm MIDI", 3, 1, ("resource", "verification", "language")),
	("Lobby MIDI", 4, 1, ("lobby",)),
	("Table MIDI", 5, 1, ("table",)),
)

# The collision floor of the two walkable rooms. The region anchors are at world
# y = REGION_Y and the character has to stand on the floor instead of on the
# anchor, so the floor starts one tile below the anchor: tile row 33, i.e. world
# y = REGION_Y + 32. The tile under the anchor itself stays air and carries the
# spawn entity, which makes the spawn search find a point that is not inside a
# solid. The offset is region relative, so it is added to each room's own oy.
FLOOR_OFFSET = 32.0
FLOOR_TILE_Y = 33
# Width of a collision band in world units: one tile, which is what the
# decoration has to mirror so a wall the player can see is a wall they cannot
# walk through.
COLLISION_BAND = float(TILE_SIZE)

# The writer and reader both swap 32 bit integers only on big endian builds
# (`SwapEndianInPlace`, src/engine/shared/datafile.cpp:30-35).
INT_FORMAT = "<i" if sys.byteorder == "little" else ">i"
HEADER_INT_FORMAT = "<8i" if sys.byteorder == "little" else ">8i"
ITEM_TYPE_FORMAT = "<3i" if sys.byteorder == "little" else ">3i"

HEADER_MAGIC = b"DATA"
# magic + eight ints, see CDatafileHeader (src/engine/shared/datafile.cpp:93-111)
HEADER_SIZE = 4 + 8 * 4
HEADER_SIZE_OFFSET = 16  # id + version + size + swaplen

# ---------------------------------------------------------------------------
# Table room geometry. The play row is CLayout::TABLE_CENTER_Y = -100 and the
# two opponents stand at CLayout::OTHER_Y = -260, so the felt has to reach above
# them and stop before the hand row at CLayout::HAND_Y = 200.
# ---------------------------------------------------------------------------

TABLE_CY = -100.0
WOOD_RX, WOOD_RY = 360.0, 270.0
GOLD_RX, GOLD_RY = 344.0, 254.0
SEAM_RX, SEAM_RY = 337.0, 247.0
FELT_RX, FELT_RY = 330.0, 240.0

# X of the two opponent seats, presentation.h CLayout::OTHER_LEFT_X/OTHER_RIGHT_X.
# The cushions have to move with them: a fan of twenty cards reaches 140 units to
# each side of its seat, so the seats sit at 180 to keep both fans apart.
TABLE_OPPONENT_SEAT_X = 180.0

# The floor stops short of the wall, which is the band across the top of the
# screen; the trim hides the seam. The boundary sits above the opponents so the
# wall reads behind them. The top of the wall band is the collision ceiling of
# the room (ROOM_TOP), so a wall the player can see is a wall they cannot pass.
FLOOR_TOP = -340.0
# Region relative offset of the collision ceiling, 31 tiles above the anchor. The
# room tile rectangle starts at ROOM_TOP, which is the same line in absolute
# world space because every anchor sits at REGION_Y = 1024 = 32 tiles and the
# grid starts at the world origin. Decor is written relative to the anchor, so
# WALL_TOP is the offset, not the absolute row.
ROOM_CEILING = ROOM_TOP - REGION_Y
WALL_TOP = ROOM_CEILING
# Half width of a room's decoration. It is the *inner* edge of the one tile
# thick collision band: the room tile rectangle reaches 1216 and the band eats one
# 32 unit tile on each side, so decor ends at 1184 and the wall the player sees is
# exactly the wall that stops them.
ROOM_HALF_WIDTH = 1184.0
FLOOR_BOTTOM = 820.0
WALL_PANEL_STEP = 260.0
WALL_PANEL_HALF = 92.0

# Lobby thumbnail table. It is much smaller than the playing table because it
# only has to hold three avatars: CLayout::LOBBY_TABLE_Y = -150, seats at
# (-150, -205), (150, -205) and (0, -250).
LOBBY_TABLE_Y = -150.0
LOBBY_TABLE_RX, LOBBY_TABLE_RY = 200.0, 74.0
LOBBY_SEATS = ((-150.0, -205.0), (150.0, -205.0), (0.0, -250.0))

# Resource room: the grid is 16 columns of RESOURCE_STEP_X = 50 and five rows
# of RESOURCE_STEP_Y = 42 starting at RESOURCE_FIRST_Y = -340, so it covers
# x in [-375, 375] and y in [-372, -172] with 64 unit bodies.
RESOURCE_PANEL = (-486.0, -396.0, 486.0, -20.0)
RESOURCE_FLOOR_TOP = -430.0

# Language selection room: a fixed solid room with two symmetric options at
# (ox - 160, oy) and (ox + 160, oy).
LANGUAGE_FLOOR_TOP = -340.0
LANGUAGE_OPTION_X = 160.0

# Verification room: the prompt line of CLayout::VERIFICATION_PROMPT_Y = -230, the
# code row at -180, the two candidate rows at 116 and 190 and the CONFIRM button at
# 300. The room is fully solid, so these numbers only place decor behind the
# projected objects: the player never stands anywhere but the anchor.
VERIFICATION_FLOOR_TOP = -340.0
VERIFICATION_PROMPT_PANEL = (-500.0, -300.0, 500.0, -116.0)
VERIFICATION_CANDIDATE_AREA = (-196.0, 56.0, 196.0, 244.0)
VERIFICATION_CONFIRM_Y = 300.0
VERIFICATION_CANDIDATE_X = (-126.0, -42.0, 42.0, 126.0)
VERIFICATION_CANDIDATE_Y = (116.0, 190.0)

# Smoothness of the ellipse approximation: each band is one trapezoid quad.
BIG_BANDS = 40
SMALL_BANDS = 12
CHIP_BANDS = 8


def pack_ints(values: list[int]) -> bytes:
	"""32 bit integers in host order, matching CDataFileWriter's endian swap.

	Byte patterns are the ones the C++ side writes into an `int`, so a value whose
	top bit is set is stored as its two's complement negative number.
	"""
	signed = [value - 0x100000000 if value > 0x7FFFFFFF else value for value in values]
	return struct.pack(INT_FORMAT[0] + f"{len(signed)}i", *signed)


def name_ints(text: str, count: int = 3) -> list[int]:
	"""Pack a short item name the way `StrToInts` does.

	`StrToInts` (src/game/gamecore.cpp:72-90) copies four bytes per integer in
	MSB-first order, adds 128 to each byte and stores the result, then clears the
	low byte of the last integer because it is always the terminator. The byte
	value is masked to 8 bits because the C code adds 128 to a signed `char`, so a
	byte above 0x7f wraps to a small positive value and `IntsToStr`
	(src/game/gamecore.cpp:92-121) reverses it exactly.
	"""
	raw = text.encode("utf8") + b"\0"
	if len(raw) > count * 4:
		raise SystemExit(f"name '{text}' does not fit in {count} integers")
	values: list[int] = []
	for index in range(count):
		packed = 0
		for offset in range(4):
			position = index * 4 + offset
			byte = raw[position] if position < len(raw) else 0
			packed |= ((byte + 128) & 0xFF) << (8 * (3 - offset))
		values.append(packed)
	# Last byte is always zero and unused in this format.
	values[-1] &= 0xFFFFFF00
	return values


def ints_name(values: list[int]) -> str:
	"""Reverse of `name_ints`, mirroring `IntsToStr` for the checker."""
	raw = bytearray()
	for value in values:
		for shift in (24, 16, 8, 0):
			raw.append((((value >> shift) & 0xFF) - 128) & 0xFF)
	raw[-1] = 0
	return raw.split(b"\0", 1)[0].decode("utf8")


def tile_of(world_x: float, world_y: float) -> tuple[int, int]:
	"""World position to tile index, the way `CCollision` reads it back.

	`CCollision::GetTile` casts the world position to int and divides by 32, which
	floors for positive coordinates, so the generator uses floor() as well;
	`check_map` asserts that the two agree for every anchor and room corner.
	"""
	return (
		math.floor((world_x - WORLD_LEFT) / TILE_SIZE),
		math.floor((world_y - WORLD_TOP) / TILE_SIZE),
	)


def room_tiles(half_width: float, origin_x: float) -> tuple[int, int, int, int]:
	"""(x0, y0, x1, y1) inclusive tile rectangle of one room."""
	x0, y0 = tile_of(origin_x - half_width, ROOM_TOP)
	x1, y1 = tile_of(origin_x + half_width - 1.0, ROOM_BOTTOM - 1.0)
	return x0, y0, x1, y1


def pack_tiles(width: int, height: int) -> bytes:
	"""Tile array in map order, one 4 byte tile per cell.

	Each tile is `index, flags, skip, must_be_0` (src/game/mapitems.h:350-357).

	The game layer is the collision of the whole map, and the two kinds of room
	need opposite things from it:

	* The resource room and the lobby are places a player walks in. They get a
	  floor, two side walls and a ceiling, all one tile thick, and their interior
	  stays air. The character stands on world y = REGION_Y + FLOOR_OFFSET and can
	  walk and jump inside the rectangle the decoration draws.
	* The table is a fixed composition. A seated player must not move at all, so
	  its whole rectangle is solid. `CCollision::MoveBox` only pushes a box out
	  of a wall when it is already overlapping one, and the controller keeps the
	  seated character at zero velocity on the room anchor, so the fully solid
	  rectangle pins the tee instead of ejecting it. The verification room is the
	  same fixed composition: its whole rectangle is solid, so the player cannot
	  walk away from the card code.

	The one tile border of the map is solid as well, so a character that somehow
	leaves its room cannot walk out of the world. The spawn entity sits on the
	anchor tile of the two walkable rooms and on no tile of the table or the
	verification room: the stock spawn search needs a free point, and a fixed room
	has none by design.
	"""
	data = bytearray(width * height * 4)

	def put(x: int, y: int, index: int) -> None:
		offset = (y * width + x) * 4
		data[offset] = index

	def fill(x0: int, y0: int, x1: int, y1: int, index: int) -> None:
		for y in range(y0, y1 + 1):
			for x in range(x0, x1 + 1):
				put(x, y, index)

	for y in range(height):
		for x in range(width):
			if x == 0 or y == 0 or x == width - 1 or y == height - 1:
				put(x, y, TILE_SOLID)

	for region in REGIONS:
		origin_x, origin_y = region["origin"]
		x0, y0, x1, y1 = room_tiles(region["half_width"], origin_x)
		if region["name"] in ("table", "verification", "language"):
			# No spawn, no air: the seated viewer and the code room are pinned by
			# geometry. The code room draws its whole interaction in the
			# projection, so the character only has to stay where it is.
			fill(x0, y0, x1, y1, TILE_SOLID)
			continue

		# Side walls, ceiling and floor of a walkable room.
		fill(x0, y0, x0, y1, TILE_SOLID)
		fill(x1, y0, x1, y1, TILE_SOLID)
		fill(x0, y0, x1, y0, TILE_SOLID)
		fill(x0, FLOOR_TILE_Y, x1, y1, TILE_SOLID)

		# The anchor tile itself stays air and carries the spawn entity, so the
		# spawn search finds a free point on the floor the room decorates.
		spawn_x, spawn_y = tile_of(origin_x, origin_y)
		put(spawn_x, spawn_y, SPAWN_TILE_INDEX)

	return bytes(data)


def fx(value: float) -> int:
	"""World units to 22.10 fixed point."""
	return int(round(value * FIXED_ONE))


def rgba(r: int, g: int, b: int, a: int = 255) -> tuple[int, int, int, int]:
	return (r, g, b, a)


def mix(c0: tuple[int, int, int, int], c1: tuple[int, int, int, int], t: float) -> tuple[int, int, int, int]:
	return (
		int(round(c0[0] + (c1[0] - c0[0]) * t)),
		int(round(c0[1] + (c1[1] - c0[1]) * t)),
		int(round(c0[2] + (c1[2] - c0[2]) * t)),
		int(round(c0[3] + (c1[3] - c0[3]) * t)),
	)


def shade(c: tuple[int, int, int, int], factor: float) -> tuple[int, int, int, int]:
	return (
		max(0, min(255, int(round(c[0] * factor)))),
		max(0, min(255, int(round(c[1] * factor)))),
		max(0, min(255, int(round(c[2] * factor)))),
		c[3],
	)


def pack_quad(
	corners: tuple[tuple[float, float], tuple[float, float], tuple[float, float], tuple[float, float]],
	colors: tuple[
		tuple[int, int, int, int],
		tuple[int, int, int, int],
		tuple[int, int, int, int],
		tuple[int, int, int, int],
	],
) -> bytes:
	"""One CQuad: four corners in TL, TR, BL, BR order, their colours and a centre.

	The corner order matches the editor's default quad
	(src/game/editor/mapitems/layer_quads.cpp:42-82), which the renderer relies
	on when it maps vertex j to `m_aPoints[j]`
	(src/game/map/render_layer.cpp:1165-1182). Texture coordinates are the unit
	square times 1024; they are unused for an untextured layer but the editor
	expects them.
	"""
	centre_x = sum(c[0] for c in corners) / 4.0
	centre_y = sum(c[1] for c in corners) / 4.0

	ints: list[int] = []
	for x, y in corners:
		ints += [fx(x), fx(y)]
	ints += [fx(centre_x), fx(centre_y)]
	for r, g, b, a in colors:
		ints += [r, g, b, a]
	ints += [0, 0, FIXED_ONE, 0, 0, FIXED_ONE, FIXED_ONE, FIXED_ONE]
	ints += [-1, 0, -1, 0]  # m_PosEnv, m_PosEnvOffset, m_ColorEnv, m_ColorEnvOffset
	return pack_ints(ints)


def rect(
	x0: float,
	y0: float,
	x1: float,
	y1: float,
	top: tuple[int, int, int, int],
	bottom: tuple[int, int, int, int] | None = None,
	left_factor: float = 1.0,
) -> bytes:
	"""Axis aligned quad; `top` is the colour of the y0 edge and `bottom` of y1."""
	bottom = top if bottom is None else bottom
	return pack_quad(
		((x0, y0), (x1, y0), (x0, y1), (x1, y1)),
		(shade(top, left_factor), top, shade(bottom, left_factor), bottom),
	)


def ellipse_half_width(rx: float, ry: float, y: float) -> float:
	ratio = y / ry
	inside = max(0.0, 1.0 - ratio * ratio)
	return rx * math.sqrt(inside)


def ellipse(
	cx: float,
	cy: float,
	rx: float,
	ry: float,
	bands: int,
	top: tuple[int, int, int, int],
	bottom: tuple[int, int, int, int],
	left_factor: float = 1.0,
) -> list[bytes]:
	"""Filled ellipse as horizontal trapezoid bands, shaded top to bottom.

	A single quad cannot describe an ellipse, and a triangle fan would need a
	corner order the quad renderer does not use, so the disc is cut into bands.
	Neighbouring bands share the colour of their common edge, which keeps the
	gradient continuous.
	"""
	quads: list[bytes] = []
	for band in range(bands):
		y0 = -ry + 2.0 * ry * band / bands
		y1 = -ry + 2.0 * ry * (band + 1) / bands
		w0 = ellipse_half_width(rx, ry, y0)
		w1 = ellipse_half_width(rx, ry, y1)
		c0 = mix(top, bottom, band / bands)
		c1 = mix(top, bottom, (band + 1) / bands)
		quads.append(
			pack_quad(
				((cx - w0, cy + y0), (cx + w0, cy + y0), (cx - w1, cy + y1), (cx + w1, cy + y1)),
				(shade(c0, left_factor), c0, shade(c1, left_factor), c1),
			)
		)
	return quads


def ellipse_ring(
	cx: float,
	cy: float,
	rx: float,
	ry: float,
	thickness: float,
	bands: int,
	color: tuple[int, int, int, int],
) -> list[bytes]:
	"""Hollow ellipse of constant thickness, built from the same horizontal bands."""
	quads: list[bytes] = []
	inner_rx = max(0.0, rx - thickness)
	inner_ry = max(0.0, ry - thickness)
	for band in range(bands):
		y0 = -ry + 2.0 * ry * band / bands
		y1 = -ry + 2.0 * ry * (band + 1) / bands
		outer0 = ellipse_half_width(rx, ry, y0)
		outer1 = ellipse_half_width(rx, ry, y1)
		inner0 = ellipse_half_width(inner_rx, inner_ry, y0)
		inner1 = ellipse_half_width(inner_rx, inner_ry, y1)
		quads.append(
			pack_quad(
				((cx - outer0, cy + y0), (cx - inner0, cy + y0), (cx - outer1, cy + y1), (cx - inner1, cy + y1)),
				(color, color, color, color),
			)
		)
		quads.append(
			pack_quad(
				((cx + inner0, cy + y0), (cx + outer0, cy + y0), (cx + inner1, cy + y1), (cx + outer1, cy + y1)),
				(color, color, color, color),
			)
		)
	return quads


def diamond(cx: float, cy: float, radius: float, color: tuple[int, int, int, int]) -> bytes:
	"""Rotated square, used as a card suit pip on the floor."""
	return pack_quad(
		((cx, cy - radius), (cx + radius, cy), (cx, cy + radius), (cx - radius, cy)),
		(color, color, color, color),
	)


def chip(cx: float, cy: float, radius: float) -> list[bytes]:
	"""Poker chip: alternating rim colours, read as a stack of stripes."""
	quads: list[bytes] = []
	rim_light = rgba(214, 208, 196)
	rim_dark = rgba(168, 58, 58)
	for band in range(CHIP_BANDS):
		y0 = -radius + 2.0 * radius * band / CHIP_BANDS
		y1 = -radius + 2.0 * radius * (band + 1) / CHIP_BANDS
		w0 = ellipse_half_width(radius, radius, y0)
		w1 = ellipse_half_width(radius, radius, y1)
		color = rim_light if band % 2 == 0 else rim_dark
		quads.append(
			pack_quad(
				((cx - w0, cy + y0), (cx + w0, cy + y0), (cx - w1, cy + y1), (cx + w1, cy + y1)),
				(color, color, color, color),
			)
		)
	return quads


def room_shell(
	ox: float,
	oy: float,
	floor_top: float,
	floor_bottom: float,
	floor_top_color: tuple[int, int, int, int],
	floor_bottom_color: tuple[int, int, int, int],
	wall_top_color: tuple[int, int, int, int],
	wall_bottom_color: tuple[int, int, int, int],
	trim_color: tuple[int, int, int, int],
) -> list[bytes]:
	"""Floor, wall, wall panels and skirting of one room, relative to its anchor."""
	quads: list[bytes] = []
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + floor_top, ox + ROOM_HALF_WIDTH, oy + floor_bottom,
		floor_top_color, floor_bottom_color))
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + WALL_TOP, ox + ROOM_HALF_WIDTH, oy + floor_top,
		wall_top_color, wall_bottom_color))

	# Wall panels: slight vertical relief plus a bead, so the top of the screen
	# is not a flat black band.
	panel_x = -ROOM_HALF_WIDTH + WALL_PANEL_STEP * 0.5
	while panel_x + WALL_PANEL_HALF <= ROOM_HALF_WIDTH + 0.001:
		quads.append(rect(ox + panel_x - WALL_PANEL_HALF, oy + WALL_TOP,
			ox + panel_x + WALL_PANEL_HALF, oy + floor_top,
			shade(wall_top_color, 1.18), shade(wall_bottom_color, 1.18)))
		quads.append(rect(ox + panel_x - WALL_PANEL_HALF, oy + WALL_TOP,
			ox + panel_x - WALL_PANEL_HALF + 3.0, oy + floor_top, trim_color))
		quads.append(rect(ox + panel_x + WALL_PANEL_HALF - 3.0, oy + WALL_TOP,
			ox + panel_x + WALL_PANEL_HALF, oy + floor_top, trim_color))
		panel_x += WALL_PANEL_STEP

	# Skirting board where the wall meets the floor.
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + floor_top - 14.0, ox + ROOM_HALF_WIDTH,
		oy + floor_top, shade(trim_color, 0.45), shade(trim_color, 0.3)))
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + floor_top - 5.0, ox + ROOM_HALF_WIDTH,
		oy + floor_top, trim_color))
	return quads


def room_collision_quads(
	ox: float,
	oy: float,
	room_half_width: float,
	floor_color: tuple[int, int, int, int],
	wall_color: tuple[int, int, int, int],
) -> list[bytes]:
	"""Decoration drawn exactly where the collision of one walkable room is.

	The game tile layer is not drawn by the client (it is an entity layer, and
	`cl_overlay_entities` defaults to 0), so a wall the player collides with would
	otherwise be invisible. These quads put a surface on the floor, the two side
	walls and the ceiling of the collision rectangle, so what the player sees is
	what stops them.

	The floor top is the region relative FLOOR_OFFSET below the anchor, which is
	where the tile floor starts; the character stands on it and the projected
	objects of the room are above it.
	"""
	# Inside edge of the one tile thick collision band.
	inner_left = ox - room_half_width + COLLISION_BAND
	inner_right = ox + room_half_width - COLLISION_BAND
	ceiling_bottom = oy + WALL_TOP + COLLISION_BAND

	quads: list[bytes] = []
	# Floor: a lit top edge and a darker body, so the standing line reads. The
	# ceiling and the floor body are region relative, so this room's oy is added
	# exactly once to each of them.
	floor_top = oy + FLOOR_OFFSET
	quads.append(rect(inner_left, floor_top, inner_right, oy + FLOOR_BOTTOM,
		shade(floor_color, 1.25), shade(floor_color, 0.7)))
	quads.append(rect(inner_left, floor_top, inner_right, floor_top + 4.0,
		shade(floor_color, 1.6)))
	# Side walls and ceiling, covering the full collision band.
	quads.append(rect(ox - room_half_width, oy + WALL_TOP, inner_left, oy + FLOOR_BOTTOM,
		shade(wall_color, 0.8), shade(wall_color, 0.55)))
	quads.append(rect(inner_right, oy + WALL_TOP, ox + room_half_width, oy + FLOOR_BOTTOM,
		shade(wall_color, 0.8), shade(wall_color, 0.55)))
	quads.append(rect(inner_left, oy + WALL_TOP, inner_right, ceiling_bottom,
		shade(wall_color, 0.9), shade(wall_color, 0.65)))
	return quads


def resource_room_quads(ox: float, oy: float) -> list[bytes]:
	"""Cold exhibition hall that holds the 80 skin entries and the LOAD button.

	The skin grid of the projection covers x in [-416, 416] and y in [-368, -56],
	and the LOAD button sits at (0, 90). The floor is therefore drawn from well
	above the grid down past the button, and the wall starts above the grid, so
	every projected object stands on a quiet surface with enough contrast for a
	white card face.
	"""
	quads = room_shell(
		ox, oy, RESOURCE_FLOOR_TOP, FLOOR_BOTTOM,
		rgba(40, 47, 58), rgba(24, 29, 38),
		rgba(30, 37, 48), rgba(22, 28, 37),
		rgba(122, 158, 172, 90),
	)

	# Floor grid: a showroom floor reads as tiles without competing with the
	# cards, which are the only bright objects of this room.
	for index in range(-7, 8):
		x = ox + index * 130.0
		quads.append(rect(x - 1.0, oy + RESOURCE_FLOOR_TOP, x + 1.0, oy + FLOOR_BOTTOM,
			rgba(104, 144, 162, 26)))
	for index in range(5):
		y = oy + RESOURCE_FLOOR_TOP + 74.0 + index * 196.0
		quads.append(rect(ox - ROOM_HALF_WIDTH, y, ox + ROOM_HALF_WIDTH, y + 2.0,
			rgba(104, 144, 162, 22)))

	# Display panel behind the grid. It is one step lighter than the wall, so the
	# grid reads as a lit board instead of cards floating in a dark room.
	x0, y0, x1, y1 = RESOURCE_PANEL
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y1, rgba(56, 67, 82, 210), rgba(46, 56, 70, 210)))
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y0 + 4.0, rgba(150, 200, 216, 70)))
	quads.append(rect(ox + x0, oy + y1 - 3.0, ox + x1, oy + y1, rgba(24, 30, 39, 160)))
	for side in (-1.0, 1.0):
		quads.append(rect(ox + side * x1 - 3.0, oy + y0, ox + side * x1, oy + y1,
			rgba(150, 200, 216, 46)))

	# Ceiling strip and two cool lamps: the only strong light of the room, kept
	# above the grid.
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + WALL_TOP, ox + ROOM_HALF_WIDTH, oy + WALL_TOP + 8.0,
		rgba(150, 200, 216, 34)))
	for side in (-1.0, 1.0):
		lamp_x = ox + side * 520.0
		quads += ellipse(lamp_x, oy - 620.0, 150.0, 90.0, SMALL_BANDS,
			rgba(150, 200, 216, 18), rgba(150, 200, 216, 6))
		quads += ellipse(lamp_x, oy - 620.0, 42.0, 16.0, CHIP_BANDS,
			rgba(206, 236, 246, 120), rgba(150, 200, 216, 70))
	return quads


def lobby_quads(ox: float, oy: float) -> list[bytes]:
	"""Warm lounge with the thumbnail table of the three seats.

	The thumbnail table is not the playing table: it is a small round table that
	the three lobby avatars stand around, at CLayout::LOBBY_TABLE_Y = -150, so a
	client in the lobby reads "there is a table with three people" without
	seeing a second full size table.
	"""
	quads = room_shell(
		ox, oy, -360.0, FLOOR_BOTTOM,
		rgba(58, 46, 42), rgba(34, 27, 25),
		rgba(46, 36, 40), rgba(33, 26, 29),
		rgba(186, 148, 96, 90),
	)

	# Carpet: a warm rectangle inside the room, clear of the wall and of the
	# local tee at the anchor.
	quads.append(rect(ox - 700.0, oy - 336.0, ox + 700.0, oy + 330.0,
		rgba(84, 46, 48), rgba(64, 34, 38)))
	quads.append(rect(ox - 700.0, oy - 336.0, ox + 700.0, oy - 330.0, rgba(214, 168, 108, 110)))
	quads.append(rect(ox - 700.0, oy + 324.0, ox + 700.0, oy + 330.0, rgba(214, 168, 108, 90)))
	for side in (-1.0, 1.0):
		quads.append(rect(ox + side * 700.0 - 3.0, oy - 336.0, ox + side * 700.0, oy + 330.0,
			rgba(214, 168, 108, 90)))

	# Warm light pools on the wall, and two framed panels to read as a lounge.
	for side in (-1.0, 1.0):
		quads += ellipse(ox + side * 560.0, oy - 560.0, 190.0, 110.0, SMALL_BANDS,
			rgba(246, 206, 130, 20), rgba(246, 206, 130, 8))
		quads += ellipse(ox + side * 560.0, oy - 560.0, 54.0, 20.0, CHIP_BANDS,
			rgba(252, 224, 160, 120), rgba(226, 184, 112, 70))

	# Thumbnail table: shadow, wood, gold inlay, felt, highlight.
	table_y = oy + LOBBY_TABLE_Y
	for inset, alpha in ((0.0, 80), (12.0, 44)):
		quads += ellipse(ox + 6.0, table_y + 8.0, LOBBY_TABLE_RX + inset, LOBBY_TABLE_RY + inset,
			SMALL_BANDS, rgba(0, 0, 0, alpha), rgba(0, 0, 0, alpha))
	quads += ellipse(ox, table_y, LOBBY_TABLE_RX, LOBBY_TABLE_RY, BIG_BANDS,
		rgba(150, 100, 60), rgba(84, 52, 32), left_factor=0.93)
	quads += ellipse(ox, table_y, LOBBY_TABLE_RX - 14.0, LOBBY_TABLE_RY - 10.0, BIG_BANDS,
		rgba(226, 190, 112), rgba(146, 108, 56), left_factor=0.94)
	quads += ellipse(ox, table_y, LOBBY_TABLE_RX - 26.0, LOBBY_TABLE_RY - 20.0, BIG_BANDS,
		rgba(36, 92, 64), rgba(18, 56, 38), left_factor=0.94)
	quads += ellipse_ring(ox, table_y, LOBBY_TABLE_RX - 34.0, LOBBY_TABLE_RY - 28.0, 2.5,
		SMALL_BANDS, rgba(150, 198, 168, 40))

	# Cushions under the three lobby avatars, slightly below each seat so the
	# avatar reads as sitting in front of it.
	for seat_x, seat_y in LOBBY_SEATS:
		cushion_y = oy + seat_y + 26.0
		quads += ellipse(ox + seat_x, cushion_y, 52.0, 18.0, SMALL_BANDS,
			rgba(64, 30, 32), rgba(44, 20, 24))
		quads += ellipse_ring(ox + seat_x, cushion_y, 54.0, 20.0, 2.0, SMALL_BANDS,
			rgba(206, 172, 100, 140))

	# Doorway on the right wall and a sideboard on the left, so the room has a
	# direction without adding a second table.
	quads.append(rect(ox + 860.0, oy - 760.0, ox + 1000.0, oy - 360.0, rgba(20, 16, 18)))
	quads.append(rect(ox + 860.0, oy - 760.0, ox + 868.0, oy - 360.0, rgba(214, 168, 108, 130)))
	quads.append(rect(ox + 992.0, oy - 760.0, ox + 1000.0, oy - 360.0, rgba(214, 168, 108, 130)))
	quads.append(rect(ox + 868.0, oy - 760.0, ox + 992.0, oy - 752.0, rgba(214, 168, 108, 130)))
	quads.append(rect(ox - 980.0, oy - 470.0, ox - 760.0, oy - 360.0,
		rgba(92, 62, 40), rgba(62, 40, 26)))
	quads.append(rect(ox - 980.0, oy - 470.0, ox - 760.0, oy - 462.0, rgba(206, 172, 100, 140)))
	return quads


def table_room_quads(ox: float, oy: float) -> list[bytes]:
	"""Full card room: the playing table of CLayout::TABLE_CENTER_Y."""
	quads = room_shell(
		ox, oy, FLOOR_TOP, FLOOR_BOTTOM,
		rgba(38, 40, 46), rgba(20, 21, 25),
		rgba(30, 28, 36), rgba(24, 23, 30),
		rgba(150, 122, 74, 70),
	)

	table_x = ox
	table_y = oy + TABLE_CY

	# Soft shadow: three shells of decreasing alpha stand in for a blur.
	for inset, alpha in ((0.0, 96), (18.0, 54), (38.0, 26)):
		quads += ellipse(table_x + 8.0, table_y + 14.0, WOOD_RX + inset, WOOD_RY + inset,
			BIG_BANDS, rgba(0, 0, 0, alpha), rgba(0, 0, 0, alpha))

	# Table: wooden rim, gold inlay, dark seam, felt.
	quads += ellipse(table_x, table_y, WOOD_RX, WOOD_RY, BIG_BANDS,
		rgba(146, 96, 56), rgba(76, 46, 28), left_factor=0.92)
	quads += ellipse(table_x, table_y, GOLD_RX, GOLD_RY, BIG_BANDS,
		rgba(222, 186, 108), rgba(140, 104, 52), left_factor=0.93)
	quads += ellipse(table_x, table_y, SEAM_RX, SEAM_RY, BIG_BANDS,
		rgba(58, 38, 20), rgba(40, 26, 14), left_factor=0.94)
	quads += ellipse(table_x, table_y, FELT_RX, FELT_RY, BIG_BANDS,
		rgba(34, 92, 64), rgba(17, 56, 38), left_factor=0.94)

	# Stitched hairline just inside the felt edge.
	quads += ellipse_ring(table_x, table_y, FELT_RX - 14.0, FELT_RY - 14.0, 3.0, BIG_BANDS,
		rgba(150, 198, 168, 40))

	# Warm light pool over the middle of the felt, so the cloth is not flat.
	quads += ellipse(table_x, table_y - 26.0, 214.0, 148.0, SMALL_BANDS,
		rgba(126, 196, 158, 30), rgba(126, 196, 158, 8))

	# Brass studs on the wooden rim.
	for step in range(8):
		angle = step * math.pi / 4.0
		stud_x = table_x + math.cos(angle) * (WOOD_RX - 17.0)
		stud_y = table_y + math.sin(angle) * (WOOD_RY - 17.0)
		quads += ellipse(stud_x, stud_y, 8.0, 5.0, 4, rgba(232, 206, 140), rgba(150, 116, 58))

	# Seat cushions: the two opponents at CLayout::OTHER_LEFT_X / OTHER_RIGHT_X
	# and the local seat below the table centre, under the own tee at (0, 0).
	for side in (-1.0, 1.0):
		seat_x = ox + side * TABLE_OPPONENT_SEAT_X
		seat_y = oy - 240.0
		quads += ellipse(seat_x, seat_y, 62.0, 21.0, SMALL_BANDS,
			rgba(12, 44, 30), rgba(8, 32, 22))
		quads += ellipse_ring(seat_x, seat_y, 64.0, 23.0, 2.5, SMALL_BANDS,
			rgba(206, 172, 100, 150))
	quads += ellipse(ox, oy + 124.0, 70.0, 18.0, SMALL_BANDS,
		rgba(12, 44, 30), rgba(8, 32, 22))
	quads += ellipse_ring(ox, oy + 124.0, 72.0, 20.0, 2.0, SMALL_BANDS,
		rgba(206, 172, 100, 120))

	# Chips on the floor beside the table, clear of the hand row (y = 200,
	# |x| <= 190) and of the hint card at (300, 90).
	for side in (-1.0, 1.0):
		for offset_x, offset_y, radius in ((300.0, 210.0, 11.0), (262.0, 246.0, 9.0), (330.0, 178.0, 8.0)):
			quads += chip(ox + side * offset_x, oy + offset_y, radius)

	# Card suit pips on the floor, outside the table silhouette.
	for side in (-1.0, 1.0):
		quads.append(diamond(ox + side * 434.0, oy - 300.0, 16.0, rgba(206, 172, 100, 110)))
		quads.append(diamond(ox + side * 434.0, oy - 230.0, 11.0, rgba(206, 172, 100, 80)))

	return quads


def verification_room_quads(ox: float, oy: float) -> list[bytes]:
	"""Sealed code room: prompt board, code row, candidate grid and CONFIRM plate.

	The room is a fixed composition, so the decoration does not describe a floor a
	player walks on. It only gives the projected objects a background: the three
	prompt labels at CLayout::VERIFICATION_PROMPT_Y, the four code cards at
	VERIFICATION_CODE_Y, the 4x2 candidate grid at VERIFICATION_CANDIDATE_FIRST_Y
	and the CONFIRM button at VERIFICATION_CONFIRM_Y. Nothing here has to align to
	the pixel, because the hit test uses the projection geometry, not the decor.
	"""
	quads = room_shell(
		ox, oy, VERIFICATION_FLOOR_TOP, FLOOR_BOTTOM,
		rgba(32, 34, 42), rgba(18, 19, 25),
		rgba(26, 26, 34), rgba(20, 20, 27),
		rgba(122, 108, 156, 80),
	)

	# Prompt board: the three labels sit on it, and its top edge is the only bright
	# line of the upper room, so the eye lands on the instruction first.
	x0, y0, x1, y1 = VERIFICATION_PROMPT_PANEL
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y1, rgba(48, 44, 66, 220), rgba(38, 35, 54, 220)))
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y0 + 4.0, rgba(178, 158, 232, 90)))
	quads.append(rect(ox + x0, oy + y1 - 3.0, ox + x1, oy + y1, rgba(20, 18, 28, 170)))

	# Code row: one continuous slot per code card, 62 apart, centred on the anchor.
	code_y = -180.0
	quads.append(rect(ox - 148.0, oy + code_y - 44.0, ox + 148.0, oy + code_y + 44.0,
		rgba(40, 37, 56, 190), rgba(30, 28, 43, 190)))
	quads.append(rect(ox - 148.0, oy + code_y - 44.0, ox + 148.0, oy + code_y - 40.0,
		rgba(178, 158, 232, 60)))
	for step in range(4):
		well_x = ox + (step - 1.5) * 62.0
		quads.append(rect(well_x - 30.0, oy + code_y - 40.0, well_x + 30.0, oy + code_y + 40.0,
			rgba(26, 24, 38, 200)))
		quads.append(diamond(well_x, oy + code_y, 9.0, rgba(178, 158, 232, 40)))

	# Candidate field: a slightly lighter plate behind the two rows, so a lifted
	# card still reads as selected against the room instead of against the wall.
	x0, y0, x1, y1 = VERIFICATION_CANDIDATE_AREA
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y1, rgba(44, 42, 60, 200), rgba(34, 32, 48, 200)))
	quads.append(rect(ox + x0, oy + y0, ox + x1, oy + y0 + 3.0, rgba(150, 134, 200, 60)))
	for row, candidate_y in enumerate(VERIFICATION_CANDIDATE_Y):
		for column, candidate_x in enumerate(VERIFICATION_CANDIDATE_X):
			quads.append(rect(ox + candidate_x - 32.0, oy + candidate_y - 32.0,
				ox + candidate_x + 32.0, oy + candidate_y + 32.0, rgba(30, 29, 43, 210)))
			# Suit pip in the corner marks the slot without covering the card face.
			quads.append(diamond(ox + candidate_x - 24.0, oy + candidate_y - 24.0, 5.0,
				rgba(150, 134, 200, 70)))

	# CONFIRM plate under the candidate field.
	quads.append(rect(ox - 76.0, oy + VERIFICATION_CONFIRM_Y - 30.0, ox + 76.0,
		oy + VERIFICATION_CONFIRM_Y + 30.0, rgba(52, 46, 30, 210), rgba(38, 34, 22, 210)))
	quads += ellipse(ox, oy + VERIFICATION_CONFIRM_Y, 84.0, 34.0, SMALL_BANDS,
		rgba(206, 172, 100, 22), rgba(206, 172, 100, 8))

	# Two suit pips on either side, clear of the candidate columns.
	for side in (-1.0, 1.0):
		quads.append(diamond(ox + side * 400.0, oy - 120.0, 16.0, rgba(178, 158, 232, 80)))
		quads.append(diamond(ox + side * 400.0, oy - 60.0, 10.0, rgba(178, 158, 232, 50)))
	return quads


def language_room_quads(ox: float, oy: float) -> list[bytes]:
	"""Entry language selection room: two symmetric countryball podiums.

	Left podium (warm crimson/gold) holds the China ball at (-160, 0) and the
	right podium (deep blue/silver) holds the USA ball at (+160, 0), matching
	CLayout::LANGUAGE_OPTION_X / CLayout::LANGUAGE_OPTION_Y in presentation.h.
	The room is a fixed solid composition, so the decor only provides contrast
	behind the two tees and their name plates.
	"""
	quads = room_shell(
		ox, oy, LANGUAGE_FLOOR_TOP, FLOOR_BOTTOM,
		rgba(34, 40, 54), rgba(20, 24, 34),
		rgba(28, 33, 46), rgba(21, 25, 36),
		rgba(132, 158, 188, 86),
	)

	# Subtle vertical divider down the middle of the room, between the two
	# options, so the left/right choice reads at a glance.
	quads.append(rect(ox - 1.5, oy + WALL_TOP, ox + 1.5, oy + FLOOR_BOTTOM,
		rgba(132, 158, 188, 34)))
	for step in range(8):
		y0 = oy - 280.0 + step * 110.0
		quads.append(rect(ox - 1.0, y0, ox + 1.0, y0 + 46.0, rgba(132, 158, 188, 22)))

	# Two mirrored podiums: each has a back panel, glow pool, ring and marker.
	podium_specs = (
		(-1.0, rgba(168, 58, 66), rgba(226, 174, 108)),
		(1.0, rgba(52, 86, 154), rgba(184, 204, 232)),
	)
	for side, body, trim in podium_specs:
		cx = ox + side * LANGUAGE_OPTION_X
		quads.append(rect(cx - 128.0, oy - 150.0, cx + 128.0, oy + 150.0,
			rgba(40, 47, 64, 205), rgba(30, 36, 50, 205)))
		quads.append(rect(cx - 128.0, oy - 150.0, cx + 128.0, oy - 146.0,
			shade(trim, 0.9)))
		quads.append(rect(cx - 128.0, oy + 146.0, cx + 128.0, oy + 150.0,
			shade(trim, 0.5)))
		quads.append(rect(cx - 128.0, oy - 150.0, cx - 124.0, oy + 150.0,
			shade(body, 1.1)))
		quads.append(rect(cx + 124.0, oy - 150.0, cx + 128.0, oy + 150.0,
			shade(body, 1.1)))
		quads += ellipse(cx, oy, 116.0, 116.0, SMALL_BANDS,
			rgba(body[0], body[1], body[2], 34), rgba(body[0], body[1], body[2], 8))
		quads += ellipse_ring(cx, oy, 86.0, 86.0, 3.0, SMALL_BANDS,
			rgba(trim[0], trim[1], trim[2], 95))
		quads.append(diamond(cx, oy - 208.0, 11.0, rgba(trim[0], trim[1], trim[2], 120)))
		quads.append(diamond(cx, oy + 208.0, 8.0, rgba(trim[0], trim[1], trim[2], 80)))

	# Cool ceiling strip and two overhead lamps above the podiums.
	quads.append(rect(ox - ROOM_HALF_WIDTH, oy + WALL_TOP, ox + ROOM_HALF_WIDTH, oy + WALL_TOP + 8.0,
		rgba(150, 186, 214, 32)))
	for side in (-1.0, 1.0):
		lamp_x = ox + side * 420.0
		quads += ellipse(lamp_x, oy - 610.0, 150.0, 88.0, SMALL_BANDS,
			rgba(150, 186, 214, 18), rgba(150, 186, 214, 6))
		quads += ellipse(lamp_x, oy - 610.0, 40.0, 15.0, CHIP_BANDS,
			rgba(206, 232, 246, 116), rgba(150, 186, 214, 66))
	return quads


def decoration_quads() -> list[tuple[int, bytes]]:
	"""Every decorative quad, tagged with the room it belongs to.

	The tag is what the checker uses to prove a quad did not leak into the gap
	between two rooms: it verifies the quad's bounding box against the rectangle
	of its tag instead of guessing the room from the coordinates.
	"""
	quads: list[tuple[int, bytes]] = []

	resource_ox, resource_oy = REGIONS[0]["origin"]
	for quad in resource_room_quads(resource_ox, resource_oy):
		quads.append((0, quad))
	# The collision of the room, drawn where it is: the game tile layer itself is
	# not rendered by the stock client.
	for quad in room_collision_quads(resource_ox, resource_oy, REGIONS[0]["half_width"],
		rgba(40, 47, 58), rgba(30, 37, 48)):
		quads.append((0, quad))

	lobby_ox, lobby_oy = REGIONS[1]["origin"]
	for quad in lobby_quads(lobby_ox, lobby_oy):
		quads.append((1, quad))
	for quad in room_collision_quads(lobby_ox, lobby_oy, REGIONS[1]["half_width"],
		rgba(58, 46, 42), rgba(46, 36, 40)):
		quads.append((1, quad))

	table_ox, table_oy = REGIONS[2]["origin"]
	for quad in table_room_quads(table_ox, table_oy):
		quads.append((2, quad))

	verification_ox, verification_oy = REGIONS[3]["origin"]
	for quad in verification_room_quads(verification_ox, verification_oy):
		quads.append((3, quad))

	language_ox, language_oy = REGIONS[4]["origin"]
	for quad in language_room_quads(language_ox, language_oy):
		quads.append((4, quad))

	return quads


def build_group_payload(start_layer: int, num_layers: int) -> bytes:
	"""CMapItemGroup_v1, src/game/mapitems.h:394-405, 28 bytes.

	Offset is zero and parallax is 100/100. Collision reads the game layer size
	but not the group offset, so a non zero offset would make the client and the
	server disagree about where a tile is, while parallax 100 keeps the
	decorative quads in plain world coordinates for every room.
	"""
	return pack_ints([
		1,  # m_Version
		0,  # m_OffsetX
		0,  # m_OffsetY
		100,  # m_ParallaxX
		100,  # m_ParallaxY
		start_layer,  # m_StartLayer
		num_layers,  # m_NumLayers
	])


def build_layer_payload(data_index: int) -> bytes:
	"""CMapItemLayerTilemap, src/game/mapitems.h:478-486, 92 bytes.

	`m_Image = -1` means the layer has no texture, so the tiles are not drawn.
	They only carry collision, spawn points and the map bounds. The item is the
	latest version rather than the 60 byte v2 prefix so the layer can carry its
	name: the loader resets an unnamed physics layer to "Game" and logs a debug
	line for it (src/engine/shared/map.cpp:339-379). The physics data indices of
	the DDRace layers are -1 because this map has none of them.
	"""
	return pack_ints([
		0,  # m_Layer.m_Version
		LAYERTYPE_TILES,  # m_Layer.m_Type
		0,  # m_Layer.m_Flags
		3,  # m_Version
		MAP_WIDTH,
		MAP_HEIGHT,
		TILESLAYERFLAG_GAME,  # m_Flags
		255, 255, 255, 255,  # m_Color
		-1,  # m_ColorEnv
		0,  # m_ColorEnvOffset
		-1,  # m_Image, no texture
		data_index,  # m_Data
		# m_aName belongs to CMapItemLayerTilemap_v3Teeworlds, i.e. it precedes the
		# DDRace physics indices (src/game/mapitems.h:460-475). Writing it last puts
		# the name into m_Tele/m_Speedup/m_Front and leaves the actual name at -1.
		*name_ints("Game"),  # m_aName
		-1, -1, -1, -1, -1,  # m_Tele, m_Speedup, m_Front, m_Switch, m_Tune
	])


def build_quad_layer_payload(quad_count: int, data_index: int) -> bytes:
	"""CMapItemLayerQuads, src/game/mapitems.h:484-495, 40 bytes."""
	return pack_ints([
		0,  # m_Layer.m_Version
		LAYERTYPE_QUADS,  # m_Layer.m_Type
		0,  # m_Layer.m_Flags
		2,  # m_Version
		quad_count,  # m_NumQuads
		data_index,  # m_Data
		-1,  # m_Image, no texture
		0, 0, 0,  # m_aName, empty
	])


def sound_source(
	ox: float,
	oy: float,
	*,
	width: float = SOUND_RECT_WIDTH,
	height: float = SOUND_RECT_HEIGHT,
	sound_env: int = -1,
	sound_env_offset: int = 0,
) -> bytes:
	"""One CSoundSource, src/game/mapitems.h:607-622, 52 bytes.

	`m_Falloff = 255` with a rectangle shape is what makes the room's music play
	at full volume everywhere inside the box and silent outside it: the mixer
	computes `Dist > FalloffDistance ? (Radius - Dist) / (Radius - FalloffDistance) : 1`
	(sound.cpp:113-135), so a falloff of 1.0 turns the whole interior into the
	constant 1.0 branch. Any smaller value would fade the music out towards the
	edge of the room, which is audible as the volume dropping when a player walks
	to the wall.

	`m_Pan = 0` and `m_Loop = 1` complete the setup: a looped source without
	panning is a bed, not a positioned prop, and `m_TimeDelay = 0` starts it with
	the round.

	`sound_env` names an envelope whose red channel is written to the voice volume
	every frame (mapsounds.cpp:234-237), which is how the two arrangements of a
	room take turns; -1 disables it and leaves the source at full volume.
	"""
	return pack_ints([
		fx(ox),  # m_Position.x
		fx(oy),  # m_Position.y
		1,  # m_Loop
		0,  # m_Pan, a bed is not panned
		0,  # m_TimeDelay, seconds
		255,  # m_Falloff, flat inside the box
		-1,  # m_PosEnv
		0,  # m_PosEnvOffset
		sound_env,  # m_SoundEnv
		sound_env_offset,  # m_SoundEnvOffset
		SOUND_SHAPE_RECTANGLE,  # m_Shape.m_Type
		fx(width),  # m_Shape.m_Rectangle.m_Width
		fx(height),  # m_Shape.m_Rectangle.m_Height
	])


def build_sound_layer_payload(source_count: int, data_index: int, sound_index: int, layer_name: str) -> bytes:
	"""CMapItemLayerSounds, src/game/mapitems.h:624-635, 40 bytes.

	Version 2 is the only version the client loads (mapsounds.cpp:127), and
	`m_aName` is the three int name used by the editor. The sound index points
	into the `MAPITEMTYPE_SOUND` items below, which is why the layer and the item
	order have to be written from the same manifest.
	"""
	return pack_ints([
		0,  # m_Layer.m_Version
		LAYERTYPE_SOUNDS,  # m_Layer.m_Type
		0,  # m_Layer.m_Flags
		2,  # m_Version
		source_count,  # m_NumSources
		data_index,  # m_Data
		sound_index,  # m_Sound
		*name_ints(layer_name),  # m_aName
	])


def build_sound_item_payload(name_data_index: int, sound_data_index: int, size: int) -> bytes:
	"""CMapItemSound, src/game/mapitems.h:637-650, 20 bytes.

	`m_External = 0` means the sample is embedded in the map, which is the whole
	point: the client decodes it with `LoadOpusFromMem` and never touches the
	disk. `m_SoundDataSize` is deprecated in the reader but still written, and the
	map data section is what actually carries the bytes.
	"""
	return pack_ints([
		1,  # m_Version
		0,  # m_External, embedded
		name_data_index,  # m_SoundName
		sound_data_index,  # m_SoundData
		size,  # m_SoundDataSize
	])


def envpoint_payload(time_ms: int, curve: int, value: float) -> bytes:
	"""One CEnvPoint, src/game/mapitems.h:505-521, 24 bytes.

	`m_Time` is a CFixedTime, which stores whole milliseconds, so the time is the
	raw millisecond count and not a 22.10 fixed point value. Values are 22.10. A
	sound envelope reads channel 0, so the other three channels are zero.
	"""
	return pack_ints([time_ms, curve, fx(value), 0, 0, 0])


def build_bgm_envelopes() -> tuple[list[tuple[int, bytes]], bytes]:
	"""The two rotation envelopes and the point block they share.

	A `CMapItemEnvelope` is a header into the single `MAPITEMTYPE_ENVPOINTS` item
	(`render_map.cpp:55-108`), so both envelopes are described against one point
	array: envelope 0 owns the first five points and envelope 1 the next five.

	Every point writes one channel, which is what `EnvelopeEval(..., Channels = 1)`
	reads, and the last point repeats the first value because the evaluator takes
	its time modulo the last point time (`render_map.cpp:273-278`).
	"""
	points: list[bytes] = []
	headers: list[tuple[int, bytes]] = []
	for name, values in BGM_ENVELOPES:
		start = len(points)
		for time_ms, curve, value in zip(BGM_ENV_TIMES, BGM_ENV_CURVES, values):
			points.append(envpoint_payload(time_ms, curve, value))
		headers.append(
			(
				len(headers),
				pack_ints([
					2,  # m_Version, below the Teeworlds bezier version so CEnvPoint is used
					1,  # m_Channels
					start,  # m_StartPoint
					len(values),  # m_NumPoints
					*name_ints(name, 8),  # m_aName
					1,  # m_Synchronized
				]),
			)
		)
	return headers, b"".join(points)


def envelope_value(values: tuple[float, ...], t_ms: float) -> float:
	"""Evaluate a rotation envelope the way `RenderEvalEnvelope` does.

	This mirrors the client including the modulo and the two curve types the
	envelopes use, so the checker can assert the complementarity the crossfade
	depends on instead of trusting the table above.
	"""
	period = BGM_ENV_TIMES[-1]
	t = t_ms % period
	for index in range(len(values) - 1):
		t0 = BGM_ENV_TIMES[index]
		t1 = BGM_ENV_TIMES[index + 1]
		if t0 <= t < t1:
			a = (t - t0) / (t1 - t0) if t1 > t0 else 0.0
			curve = BGM_ENV_CURVES[index]
			if curve == CURVETYPE_STEP:
				a = 0.0
			elif curve == CURVETYPE_SMOOTH:
				a = -2.0 * a * a * a + 3.0 * a * a
			return values[index] + (values[index + 1] - values[index]) * a
	return values[-1]


def load_sound_bytes() -> list[tuple[str, bytes]]:
	"""Read every manifest file once, so a missing one fails before any writing."""
	loaded: list[tuple[str, bytes]] = []
	for name in SOUND_MANIFEST:
		path = SOUND_DIR / f"{name}.opus"
		if not path.is_file():
			raise SystemExit(f"missing sound {path}; run tools/doudizhu/generate_audio.py first")
		data = path.read_bytes()
		if not data.startswith(b"OggS") or b"OpusHead" not in data[:256]:
			raise SystemExit(f"{path} is not an Ogg Opus stream")
		loaded.append((name, data))
	return loaded


def bgm_sources() -> list[tuple[str, int, int, list[tuple[float, float]]]]:
	"""The room music of every layer, resolved to world anchors."""
	origins = {region["name"]: region["origin"] for region in REGIONS}
	layers: list[tuple[str, int, int, list[tuple[float, float]]]] = []
	for layer_name, sound_index, sound_env, region_names in BGM_LAYERS:
		positions: list[tuple[float, float]] = []
		for region_name in region_names:
			if region_name not in origins:
				raise SystemExit(f"BGM layer {layer_name} names unknown region {region_name}")
			positions.append(origins[region_name])
		layers.append((layer_name, sound_index, sound_env, positions))
	return layers


def build_map() -> bytes:
	"""Assemble the whole datafile.

	Items are grouped by type and every type is written in ascending order, which
	is what the reader expects (`CDatafileItemType` entries must be sorted, see
	the duplicate check in src/engine/shared/datafile.cpp:398-403).
	"""
	tiles_raw = pack_tiles(MAP_WIDTH, MAP_HEIGHT)
	tagged = decoration_quads()
	quad_blobs = [blob for _, blob in tagged]
	quads_raw = b"".join(quad_blobs)
	if len(quads_raw) != QUAD_BYTES * len(quad_blobs):
		raise SystemExit("quad blob size does not match the CQuad layout")

	# The sound section is built as appended data blobs, because the item table
	# refers to data by index and the indices depend on how many blobs come
	# first. Data indices 0 and 1 are the tiles and the quads; everything after
	# them is audio.
	raw_data: list[bytes] = [tiles_raw, quads_raw]
	layers: list[tuple[int, int, bytes]] = []  # (layer id, data index, payload)
	for layer_name, sound_index, sound_env, positions in bgm_sources():
		sources = b"".join(sound_source(x, y, sound_env=sound_env) for x, y in positions)
		if len(sources) != SOUND_SOURCE_BYTES * len(positions):
			raise SystemExit(f"sound layer {layer_name} source size mismatch")
		data_index = len(raw_data)
		raw_data.append(sources)
		layers.append((len(layers) + 2, data_index, build_sound_layer_payload(len(positions), data_index, sound_index, layer_name)))

	sound_items: list[tuple[int, bytes]] = []
	for sound_id, (sound_name, sound_bytes) in enumerate(load_sound_bytes()):
		name_index = len(raw_data)
		raw_data.append(sound_name.encode("utf-8") + b"\x00")
		sound_data_index = len(raw_data)
		raw_data.append(sound_bytes)
		sound_items.append((sound_id, build_sound_item_payload(name_index, sound_data_index, len(sound_bytes))))

	# (type, id, payload). Ascending type order is required; within a type the
	# ids decide the order, and the groups reference layers by layer id.
	envelope_headers, envelope_points = build_bgm_envelopes()

	items: list[tuple[int, int, bytes]] = [
		(MAPITEMTYPE_VERSION, 0, pack_ints([1])),
		(MAPITEMTYPE_GROUP, 0, build_group_payload(0, 1)),  # decoration before the game layer
		(MAPITEMTYPE_GROUP, 1, build_group_payload(1, 1)),  # the game layer itself
		(MAPITEMTYPE_GROUP, 2, build_group_payload(2, len(layers))),  # room music, one layer per track
		(MAPITEMTYPE_LAYER, 0, build_quad_layer_payload(len(quad_blobs), 1)),
		(MAPITEMTYPE_LAYER, 1, build_layer_payload(0)),
	]
	items += [(MAPITEMTYPE_LAYER, layer_id, payload) for layer_id, _, payload in layers]
	items += [(MAPITEMTYPE_ENVELOPE, env_id, payload) for env_id, payload in envelope_headers]
	items += [(MAPITEMTYPE_ENVPOINTS, 0, envelope_points)]
	items += [(MAPITEMTYPE_SOUND, sound_id, payload) for sound_id, payload in sound_items]
	items.sort(key=lambda item: (item[0], item[1]))

	compressed = [zlib.compress(blob, 6) for blob in raw_data]

	# Group items by type into the item type table.
	item_types: list[tuple[int, int, int]] = []
	for item_type, _, _ in items:
		if item_types and item_types[-1][0] == item_type:
			item_types[-1] = (item_type, item_types[-1][1], item_types[-1][2] + 1)
		else:
			start = sum(num for _, _, num in item_types)
			item_types.append((item_type, start, 1))

	item_offsets: list[int] = []
	offset = 0
	for _, _, payload in items:
		item_offsets.append(offset)
		offset += 8 + len(payload)  # CDatafileItem is type_and_id plus size
	item_size = offset

	data_offsets: list[int] = []
	offset = 0
	for blob in compressed:
		data_offsets.append(offset)
		offset += len(blob)
	data_size = offset

	types_size = len(item_types) * 12
	offsets_size = (len(items) + 2 * len(raw_data)) * 4
	header_size = HEADER_SIZE
	swap_size = header_size + types_size + offsets_size + item_size
	file_size = swap_size + data_size

	out = bytearray()
	out += HEADER_MAGIC
	out += struct.pack(
		HEADER_INT_FORMAT,
		4,  # m_Version
		file_size - HEADER_SIZE_OFFSET,  # m_Size excludes id, version, size, swaplen
		swap_size - HEADER_SIZE_OFFSET,  # m_Swaplen
		len(item_types),
		len(items),
		len(raw_data),
		item_size,
		data_size,
	)

	for item_type, start, num in item_types:
		out += struct.pack(ITEM_TYPE_FORMAT, item_type, start, num)
	for value in item_offsets:
		out += pack_ints([value])
	for value in data_offsets:
		out += pack_ints([value])
	for blob in raw_data:
		out += pack_ints([len(blob)])

	for item_type, item_id, payload in items:
		out += struct.pack(INT_FORMAT[0] + "Ii", (item_type << 16) | item_id, len(payload))
		out += payload

	for blob in compressed:
		out += blob

	if len(out) != file_size:
		raise SystemExit(f"size mismatch: wrote {len(out)} bytes, planned {file_size}")
	return bytes(out)


def check_map(blob: bytes) -> None:
	"""Read the file back and assert the bookkeeping *and* the payloads.

	The header checks mirror `CDataFileReader::Open` and
	`CDataFileReader::Validate` (src/engine/shared/datafile.cpp:557-647,
	:380-494). The payload checks are the ones that catch a structurally valid
	file whose item bytes are wrong, which a section count check alone would
	accept.
	"""
	if blob[:4] != HEADER_MAGIC:
		raise SystemExit(f"bad magic {blob[:4]!r}")
	(
		version,
		size,
		swaplen,
		num_item_types,
		num_items,
		num_raw_data,
		item_size,
		data_size,
	) = struct.unpack(HEADER_INT_FORMAT, blob[4:HEADER_SIZE])
	if version != 4:
		raise SystemExit(f"bad version {version}")
	if size != len(blob) - HEADER_SIZE_OFFSET:
		raise SystemExit(f"m_Size {size} does not match file length {len(blob) - HEADER_SIZE_OFFSET}")
	if swaplen + HEADER_SIZE_OFFSET != len(blob) - data_size:
		raise SystemExit("m_Swaplen does not end where the data section starts")
	if item_size % 4 != 0:
		raise SystemExit(f"m_ItemSize {item_size} is not 32 bit aligned")

	pos = HEADER_SIZE
	item_types = []
	for _ in range(num_item_types):
		item_types.append(struct.unpack(ITEM_TYPE_FORMAT, blob[pos:pos + 12]))
		pos += 12

	counted = 0
	for index, (item_type, start, num) in enumerate(item_types):
		if num <= 0:
			raise SystemExit(f"item type {item_type} has no items")
		if start != counted:
			raise SystemExit(f"item type {item_type} start {start} != {counted}")
		if index + 1 < len(item_types) and item_types[index + 1][0] <= item_type:
			raise SystemExit(f"item types are not in ascending order at {item_type}")
		counted += num
	if counted != num_items:
		raise SystemExit(f"item type counts sum to {counted}, header says {num_items}")

	item_offsets = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_items)]
	pos += 4 * num_items
	data_offsets = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_raw_data)]
	pos += 4 * num_raw_data
	data_sizes = [struct.unpack(INT_FORMAT, blob[pos + 4 * i:pos + 4 * i + 4])[0] for i in range(num_raw_data)]
	pos += 4 * num_raw_data
	item_start = pos

	if item_offsets[0] != 0:
		raise SystemExit("first item offset is not zero")
	for index in range(1, num_items):
		if item_offsets[index] <= item_offsets[index - 1]:
			raise SystemExit(f"item offsets are not increasing at {index}")
		if item_offsets[index] % 4 != 0:
			raise SystemExit(f"item offset {item_offsets[index]} is not 32 bit aligned")
	for offset in item_offsets:
		if offset >= item_size:
			raise SystemExit(f"item offset {offset} reaches the end of the item section")

	items: dict[tuple[int, int], tuple[int, bytes]] = {}
	total_item_bytes = 0
	for index, offset in enumerate(item_offsets):
		header = blob[item_start + offset:item_start + offset + 8]
		type_and_id, payload_size = struct.unpack(INT_FORMAT[0] + "Ii", header)
		item_type = (type_and_id >> 16) & 0xFFFF
		item_id = type_and_id & 0xFFFF
		payload = blob[item_start + offset + 8:item_start + offset + 8 + payload_size]
		if len(payload) != payload_size:
			raise SystemExit(f"item {index} payload is truncated")
		if payload_size % 4 != 0:
			raise SystemExit(f"item {index} payload size {payload_size} is not 32 bit aligned")
		if (item_type, item_id) in items:
			raise SystemExit(f"duplicate item {item_type}:{item_id}")
		items[(item_type, item_id)] = (payload_size, payload)
		total_item_bytes += 8 + payload_size
	if total_item_bytes != item_size:
		raise SystemExit(f"item bytes sum to {total_item_bytes}, header says {item_size}")

	for expected in ((MAPITEMTYPE_VERSION, 0),
					 (MAPITEMTYPE_ENVELOPE, 0), (MAPITEMTYPE_ENVELOPE, 1), (MAPITEMTYPE_ENVPOINTS, 0),
					 (MAPITEMTYPE_GROUP, 0), (MAPITEMTYPE_GROUP, 1), (MAPITEMTYPE_GROUP, 2),
					 (MAPITEMTYPE_LAYER, 0), (MAPITEMTYPE_LAYER, 1)):
		if expected not in items:
			raise SystemExit(f"missing item {expected[0]}:{expected[1]}")

	# Version item: CMap::ValidateMapVersion requires m_Version == 1
	# (src/engine/shared/map.cpp:275-280).
	version_size, version_payload = items[(MAPITEMTYPE_VERSION, 0)]
	if version_size < 4 or pack_ints([1]) != version_payload[:4]:
		raise SystemExit("version item does not carry m_Version = 1")

	# Group items: CMap::Load requires at least the 28 byte v1 prefix
	# (src/engine/shared/map.cpp:113-126). The parallax must be 100/100, and the
	# decoration group must come before the game layer group. The third group
	# holds the room music: its layers are not rendered, so its position in the
	# group order only has to satisfy the layer index bookkeeping.
	for item_id, start_layer, num_layers in ((0, 0, 1), (1, 1, 1), (2, 2, len(BGM_LAYERS))):
		group_size, group_payload = items[(MAPITEMTYPE_GROUP, item_id)]
		if group_size != 28:
			raise SystemExit(f"group {item_id} is {group_size} bytes, expected 28")
		group = list(struct.unpack(INT_FORMAT[0] + "7i", group_payload))
		if group != [1, 0, 0, 100, 100, start_layer, num_layers]:
			raise SystemExit(f"unexpected fields in group {item_id}: {group}")

	# Quad layer: exactly the CMapItemLayerQuads struct plus its own data blob.
	quad_layer_size, quad_layer_payload = items[(MAPITEMTYPE_LAYER, 0)]
	if quad_layer_size != QUAD_LAYER_BYTES:
		raise SystemExit(f"quad layer is {quad_layer_size} bytes, expected {QUAD_LAYER_BYTES}")
	(
		quad_layer_version,
		quad_layer_type,
		quad_layer_flags,
		quad_item_version,
		quad_count,
		quad_data_index,
		quad_image,
		quad_name_0,
		quad_name_1,
		quad_name_2,
	) = struct.unpack(INT_FORMAT[0] + "10i", quad_layer_payload)
	if quad_layer_version != 0 or quad_layer_type != LAYERTYPE_QUADS or quad_layer_flags != 0:
		raise SystemExit("quad layer header is wrong")
	if quad_item_version != 2:
		raise SystemExit(f"quad layer version {quad_item_version} is not 2")
	expected_quads = decoration_quads()
	if quad_count != len(expected_quads):
		raise SystemExit(f"quad layer holds {quad_count} quads, generator makes {len(expected_quads)}")
	if quad_data_index != 1:
		raise SystemExit(f"quad layer data index is {quad_data_index}, expected 1")
	if quad_image != -1:
		raise SystemExit("quad layer references an image but the map embeds none")
	if (quad_name_0, quad_name_1, quad_name_2) != (0, 0, 0):
		raise SystemExit("quad layer name is not empty")

	# Layer item: exactly the v3 tilemap struct, 92 bytes
	# (static_assert in src/game/mapitems.h:485-488).
	layer_size, layer_payload = items[(MAPITEMTYPE_LAYER, 1)]
	if layer_size != TILE_LAYER_BYTES:
		raise SystemExit(f"tilemap layer item is {layer_size} bytes, expected {TILE_LAYER_BYTES}")
	layer = list(struct.unpack(INT_FORMAT[0] + "23i", layer_payload))
	(
		layer_version,
		layer_type,
		layer_flags,
		tilemap_version,
		width,
		height,
		flags,
		color_r,
		color_g,
		color_b,
		color_a,
		color_env,
		color_env_offset,
		image,
		data_index,
		tile_name_0,
		tile_name_1,
		tile_name_2,
		tele,
		speedup,
		front,
		switch_index,
		tune,
	) = layer
	if layer_version != 0 or layer_type != LAYERTYPE_TILES or layer_flags != 0:
		raise SystemExit("tilemap layer header is wrong")
	if tilemap_version != 3:
		raise SystemExit(f"tilemap version {tilemap_version} is not 3")
	if (width, height) != (MAP_WIDTH, MAP_HEIGHT):
		raise SystemExit(f"tilemap is {width}x{height}, expected {MAP_WIDTH}x{MAP_HEIGHT}")
	if flags != TILESLAYERFLAG_GAME:
		raise SystemExit("tilemap does not carry TILESLAYERFLAG_GAME")
	if (color_r, color_g, color_b, color_a) != (255, 255, 255, 255):
		raise SystemExit("tilemap colour is not the default the loader enforces")
	if color_env != -1 or color_env_offset != 0:
		raise SystemExit("tilemap envelope fields are not neutral")
	if image != -1:
		raise SystemExit("tilemap references an image but the map embeds none")
	if data_index != 0:
		raise SystemExit(f"tilemap data index is {data_index}, expected 0")
	if (tele, speedup, front, switch_index, tune) != (-1, -1, -1, -1, -1):
		raise SystemExit("tilemap has physics layer data but the map has no physics layers")
	if ints_name([tile_name_0, tile_name_1, tile_name_2]) != "Game":
		raise SystemExit("the game layer name is not 'Game'")

	# Rotation envelopes. A room plays two arrangements of the same music, and the
	# sound envelope of the source decides which one is audible. The headers live
	# in `MAPITEMTYPE_ENVELOPE` and the points in a single
	# `MAPITEMTYPE_ENVPOINTS` item (`render_map.cpp:55-108`), so both have to be
	# checked together against the table the generator wrote.
	expected_headers, expected_points = build_bgm_envelopes()
	if len(expected_headers) != len(BGM_ENVELOPES):
		raise SystemExit("the envelope table and the header list disagree")
	if (MAPITEMTYPE_ENVPOINTS, 0) not in items:
		raise SystemExit("missing envelope point block")
	points_size, points_payload = items[(MAPITEMTYPE_ENVPOINTS, 0)]
	if points_size != len(expected_points) or points_size != ENVPOINT_BYTES * len(BGM_ENV_TIMES) * len(BGM_ENVELOPES):
		raise SystemExit(f"envelope point block is {points_size} bytes, expected {len(expected_points)}")
	if points_payload != expected_points:
		raise SystemExit("envelope point block differs from the generator's table")
	for env_id, header in expected_headers:
		keys = (MAPITEMTYPE_ENVELOPE, env_id)
		if keys not in items:
			raise SystemExit(f"missing envelope {env_id}")
		env_size, env_payload = items[keys]
		if env_size != ENVELOPE_ITEM_BYTES:
			raise SystemExit(f"envelope {env_id} is {env_size} bytes, expected {ENVELOPE_ITEM_BYTES}")
		fields = list(struct.unpack(INT_FORMAT[0] + "13i", env_payload))
		if fields[0] != 2 or fields[1] != 1 or fields[12] != 1:
			raise SystemExit(f"envelope {env_id} header is {fields}")
		if ints_name(fields[4:12]) != BGM_ENVELOPES[env_id][0]:
			raise SystemExit(f"envelope {env_id} is named {ints_name(fields[4:12])!r}")
		if fields[2:4] != [env_id * len(BGM_ENV_TIMES), len(BGM_ENV_TIMES)]:
			raise SystemExit(f"envelope {env_id} spans points {fields[2:4]}")
		if env_payload != header:
			raise SystemExit(f"envelope {env_id} differs from the generator's header")

	# The crossfade is only a crossfade if the two curves sum to one everywhere: a
	# gap drops the room into silence and an overlap plays both arrangements at
	# once. The evaluation here mirrors `RenderEvalEnvelope`, including the modulo
	# and the SMOOTH curve, so the assertion covers the client's reading and not
	# just the table above it.
	probe_times = [float(t) for t in range(0, BGM_CYCLE_MS, 250)]
	probe_times += [0.0, 42999.0, 43000.0, 44000.0, 45000.0, 88000.0, 89000.0, 89999.0]
	for t_ms in probe_times:
		total = sum(envelope_value(values, t_ms) for _, values in BGM_ENVELOPES)
		if abs(total - 1.0) > 1e-6:
			raise SystemExit(f"rotation envelopes sum to {total} at {t_ms} ms")
		for _, values in BGM_ENVELOPES:
			value = envelope_value(values, t_ms)
			if value < -1e-6 or value > 1.0 + 1e-6:
				raise SystemExit(f"rotation envelope leaves 0..1 at {t_ms} ms: {value}")
	if abs(envelope_value(BGM_ENVELOPES[0][1], 10000.0) - 1.0) > 1e-6:
		raise SystemExit("the remix track is not at full volume in the first slot")
	if abs(envelope_value(BGM_ENVELOPES[1][1], 10000.0)) > 1e-6:
		raise SystemExit("the MIDI track is audible in the first slot")
	if abs(envelope_value(BGM_ENVELOPES[1][1], 60000.0) - 1.0) > 1e-6:
		raise SystemExit("the MIDI track is not at full volume in the second slot")
	if abs(envelope_value(BGM_ENVELOPES[0][1], 60000.0)) > 1e-6:
		raise SystemExit("the remix track is audible in the second slot")

	# Room music layers. The client only loads version 2 sound layers
	# (mapsounds.cpp:127), and a source is only enqueued when its sound index is
	# inside the loaded set, so both the layer header and the source bytes have to
	# be exactly what the generator wrote.
	data_start = len(blob) - data_size
	expected_layers = bgm_sources()
	for layer_offset, (layer_name, sound_index, sound_env, positions) in enumerate(expected_layers):
		layer_id = layer_offset + 2
		layer_keys = (MAPITEMTYPE_LAYER, layer_id)
		if layer_keys not in items:
			raise SystemExit(f"missing sound layer {layer_id}")
		sound_layer_size, sound_layer_payload = items[layer_keys]
		if sound_layer_size != SOUND_LAYER_BYTES:
			raise SystemExit(f"sound layer {layer_id} is {sound_layer_size} bytes, expected {SOUND_LAYER_BYTES}")
		(
			sl_layer_version,
			sl_type,
			sl_flags,
			sl_version,
			sl_num_sources,
			sl_data,
			sl_sound,
			*sl_name,
		) = struct.unpack(INT_FORMAT[0] + "10i", sound_layer_payload)
		if (sl_layer_version, sl_type, sl_flags) != (0, LAYERTYPE_SOUNDS, 0):
			raise SystemExit(f"sound layer {layer_id} header is wrong")
		if sl_version != 2:
			raise SystemExit(f"sound layer {layer_id} version {sl_version} is not 2")
		if sl_num_sources != len(positions):
			raise SystemExit(f"sound layer {layer_id} has {sl_num_sources} sources, expected {len(positions)}")
		if sl_sound != sound_index:
			raise SystemExit(f"sound layer {layer_id} plays sound {sl_sound}, expected {sound_index}")
		if ints_name(sl_name) != layer_name:
			raise SystemExit(f"sound layer {layer_id} is named {ints_name(sl_name)!r}, expected {layer_name!r}")

		if data_sizes[sl_data] != SOUND_SOURCE_BYTES * len(positions):
			raise SystemExit(
				f"sound layer {layer_id} data is {data_sizes[sl_data]} bytes, "
				f"expected {SOUND_SOURCE_BYTES * len(positions)}"
			)
		source_bytes = zlib.decompress(blob[data_start + data_offsets[sl_data]:])[: data_sizes[sl_data]]
		for index, (x, y) in enumerate(positions):
			fields = list(struct.unpack(INT_FORMAT[0] + "13i", source_bytes[index * SOUND_SOURCE_BYTES : (index + 1) * SOUND_SOURCE_BYTES]))
			expected_fields = [
				fx(x),
				fx(y),
				1,  # loop
				0,  # no panning
				0,  # no delay
				255,  # flat inside the box
				-1, 0,  # position envelope
				sound_env, 0,  # sound envelope
				SOUND_SHAPE_RECTANGLE,
				fx(SOUND_RECT_WIDTH),
				fx(SOUND_RECT_HEIGHT),
			]
			if fields != expected_fields:
				raise SystemExit(f"sound layer {layer_id} source {index} is {fields}, expected {expected_fields}")

	# Sound items: one per manifest entry, in manifest order. The client resolves
	# a `Sv_MapSoundGlobal` id through this list, so the id has to be the index.
	for sound_id, sound_name in enumerate(SOUND_MANIFEST):
		keys = (MAPITEMTYPE_SOUND, sound_id)
		if keys not in items:
			raise SystemExit(f"missing sound item {sound_id} ({sound_name})")
		sound_size, sound_payload = items[keys]
		if sound_size != SOUND_ITEM_BYTES:
			raise SystemExit(f"sound item {sound_id} is {sound_size} bytes, expected {SOUND_ITEM_BYTES}")
		item_version, item_external, name_index, data_index_sound, data_size_field = struct.unpack(
			INT_FORMAT[0] + "5i", sound_payload
		)
		if item_version != 1:
			raise SystemExit(f"sound item {sound_id} version {item_version} is not 1")
		if item_external != 0:
			raise SystemExit(f"sound item {sound_id} is external; the map has to embed it")
		embedded_name = zlib.decompress(blob[data_start + data_offsets[name_index]:])[: data_sizes[name_index]]
		if embedded_name != sound_name.encode("utf-8") + b"\x00":
			raise SystemExit(f"sound item {sound_id} is named {embedded_name!r}, expected {sound_name!r}")
		if data_sizes[data_index_sound] != data_size_field:
			raise SystemExit(f"sound item {sound_id} declares {data_size_field} bytes, blob is {data_sizes[data_index_sound]}")
		opus = zlib.decompress(blob[data_start + data_offsets[data_index_sound]:])[: data_sizes[data_index_sound]]
		if not opus.startswith(b"OggS") or b"OpusHead" not in opus[:256] or b"OpusTags" not in opus[:2048]:
			raise SystemExit(f"sound item {sound_id} ({sound_name}) is not an Ogg Opus stream")

	# Room coverage. The music of a room is a loop pinned to that room's anchor, so a
	# region nobody covers would be silent and a region covered twice would play
	# two beds at once. The horizontal spacing matters as well: the client cuts a
	# source off at the edge of its rectangle, so two rectangles that overlap would
	# mix the music of two rooms in the gap between them.
	covered: dict[str, set[int]] = {region["name"]: set() for region in REGIONS}
	for _, _, sound_env, region_names in BGM_LAYERS:
		for region_name in region_names:
			if region_name not in covered:
				raise SystemExit(f"BGM layer names unknown region {region_name}")
			if sound_env in covered[region_name]:
				raise SystemExit(f"region {region_name} has two layers on envelope {sound_env}")
			covered[region_name].add(sound_env)
	for region_name, envs in covered.items():
		if envs != set(range(len(BGM_ENVELOPES))):
			raise SystemExit(f"region {region_name} is covered by envelopes {sorted(envs)}, expected every one")
	boxes: list[tuple[str, int, float]] = []
	for layer_name, _, sound_env, positions in expected_layers:
		for x, _ in positions:
			boxes.append((layer_name, sound_env, x))
	for first in range(len(boxes)):
		for second in range(first + 1, len(boxes)):
			name_a, env_a, x_a = boxes[first]
			name_b, env_b, x_b = boxes[second]
			# Two arrangements of the same room share the anchor on purpose: they
			# are never audible at the same time, because the envelopes that drive
			# them are complementary. Every other pair has to be far enough apart
			# that the rectangles do not overlap, or the gap between two rooms would
			# play both rooms at once.
			if x_a == x_b and env_a != env_b:
				continue
			if abs(x_a - x_b) < SOUND_RECT_WIDTH:
				raise SystemExit(
					f"BGM rectangles of {name_a} at {x_a} and {name_b} at {x_b} overlap: "
					f"they are {abs(x_a - x_b)} apart, the box is {SOUND_RECT_WIDTH} wide"
				)

	expected_raw_data = 2 + len(expected_layers) + 2 * len(SOUND_MANIFEST)
	if num_raw_data != expected_raw_data:
		raise SystemExit(f"expected {expected_raw_data} data blobs, found {num_raw_data}")
	if data_offsets[0] != 0:
		raise SystemExit("first data offset is not zero")
	for index in range(num_raw_data):
		if data_offsets[index] >= data_size:
			raise SystemExit(f"data offset {index} reaches the end of the data section")
	expected_tiles_size = MAP_WIDTH * MAP_HEIGHT * 4
	if data_sizes[0] != expected_tiles_size:
		raise SystemExit(f"uncompressed tile size is {data_sizes[0]}, expected {expected_tiles_size}")
	expected_quad_size = QUAD_BYTES * quad_count
	if data_sizes[1] != expected_quad_size:
		raise SystemExit(
			f"uncompressed quad size is {data_sizes[1]}, expected {expected_quad_size} "
			f"({quad_count} quads of {QUAD_BYTES} bytes)"
		)

	tiles = zlib.decompress(blob[data_start + data_offsets[0]:])
	if len(tiles) != expected_tiles_size:
		raise SystemExit(f"decompressed tile data is {len(tiles)} bytes, expected {expected_tiles_size}")
	quads = zlib.decompress(blob[data_start + data_offsets[1]:])
	if len(quads) != expected_quad_size:
		raise SystemExit(f"decompressed quad data is {len(quads)} bytes, expected {expected_quad_size}")

	# Every tile must be `index, 0, 0, 0`: the loader rejects a non zero skip or
	# padding byte for version 2 layers (src/engine/shared/map.cpp:696-716).
	for index in range(MAP_WIDTH * MAP_HEIGHT):
		tile = tiles[index * 4:index * 4 + 4]
		if tile[1] != 0 or tile[2] != 0 or tile[3] != 0:
			raise SystemExit(f"tile {index} has non zero flags, skip or padding {list(tile)}")

	def tile_index(x: int, y: int) -> int:
		return tiles[(y * MAP_WIDTH + x) * 4]

	# The two runtime lookups, reproduced from src/game/collision.cpp so the map can
	# be checked against what the server will actually read rather than against the
	# generator's own idea of the grid. `GetTile` is `x / 32` on an int and
	# `GetPureMapIndex` is `round_to_int(x) / 32`, both clamped to the map. Every
	# coordinate here is positive, so integer division and floor agree; the point of
	# the two functions is that the checker notices if the generator ever shifts a
	# row again, which is exactly the bug that made the rooms immovable.
	def runtime_tile_xy(world_x: float, world_y: float) -> tuple[int, int]:
		return (
			max(0, min(MAP_WIDTH - 1, int(world_x) // TILE_SIZE)),
			max(0, min(MAP_HEIGHT - 1, int(world_y) // TILE_SIZE)),
		)

	def runtime_pure_tile_xy(world_x: float, world_y: float) -> tuple[int, int]:
		return (
			max(0, min(MAP_WIDTH - 1, math.floor(world_x + 0.5) // TILE_SIZE)),
			max(0, min(MAP_HEIGHT - 1, math.floor(world_y + 0.5) // TILE_SIZE)),
		)

	def tile_at_world(world_x: float, world_y: float) -> int:
		x, y = runtime_tile_xy(world_x, world_y)
		return tile_index(x, y)

	# Border and interior bookkeeping. The interior is not all air any more: the
	# two walkable rooms own a floor, side walls and a ceiling, and the table is
	# one solid block. What is checked here is the rule per region, because a
	# blanket "everything is air" would no longer describe the map.
	solid = 0
	air = 0
	spawns = 0
	for y in range(MAP_HEIGHT):
		for x in range(MAP_WIDTH):
			if x == 0 or y == 0 or x == MAP_WIDTH - 1 or y == MAP_HEIGHT - 1:
				if tile_index(x, y) != TILE_SOLID:
					raise SystemExit(f"border tile ({x},{y}) is {tile_index(x, y)}, expected solid")
				solid += 1
				continue
			value = tile_index(x, y)
			if value == TILE_SOLID:
				solid += 1
			elif value == TILE_AIR:
				air += 1
			elif value == SPAWN_TILE_INDEX:
				spawns += 1

	# The room rectangles must be separated by at least one solid tile so no
	# character can walk from one room into the next.
	room_rects = []
	for region in REGIONS:
		room_rects.append((region["name"], room_tiles(region["half_width"], region["origin"][0])))

	room_rects.sort(key=lambda item: item[1][0])
	for index in range(1, len(room_rects)):
		previous_name, previous = room_rects[index - 1]
		name, current = room_rects[index]
		if current[0] <= previous[2] + 1:
			raise SystemExit(
				f"rooms {previous_name} {previous} and {name} {current} are not separated by a solid band"
			)

	# Quad payload: neutral envelopes, opaque colours, the editor's texture
	# coordinates and a centre that matches the four corners. The generator's
	# own list is compared byte for byte, and each quad has to stay inside the
	# rectangle of the room it was generated for.
	expected_texcoords = [(0, 0), (FIXED_ONE, 0), (0, FIXED_ONE), (FIXED_ONE, FIXED_ONE)]
	region_rects = [
		(
			region["name"],
			(
				region["origin"][0] - region["half_width"],
				region["origin"][1] + WALL_TOP,
				region["origin"][0] + region["half_width"],
				region["origin"][1] + FLOOR_BOTTOM,
			),
		)
		for region in REGIONS
	]
	per_region = [0] * len(REGIONS)
	for quad_id in range(quad_count):
		base = quad_id * QUAD_BYTES
		raw = quads[base:base + QUAD_BYTES]
		tag, expected_blob = expected_quads[quad_id]
		if raw != expected_blob:
			raise SystemExit(f"quad {quad_id} does not match the generated payload")
		values = struct.unpack(INT_FORMAT[0] + "38i", raw)
		points = [(values[2 * i], values[2 * i + 1]) for i in range(5)]
		colours = [tuple(values[10 + 4 * i:14 + 4 * i]) for i in range(4)]
		texcoords = [(values[26 + 2 * i], values[27 + 2 * i]) for i in range(4)]
		envs = values[34:38]

		if envs != (-1, 0, -1, 0):
			raise SystemExit(f"quad {quad_id} envelope fields are {envs}, expected (-1, 0, -1, 0)")
		for corner, colour in enumerate(colours):
			if colour[3] <= 0:
				raise SystemExit(f"quad {quad_id} corner {corner} is fully transparent {colour}")
			if any(channel < 0 or channel > 255 for channel in colour):
				raise SystemExit(f"quad {quad_id} corner {corner} has an invalid colour {colour}")
		if texcoords != expected_texcoords:
			raise SystemExit(f"quad {quad_id} has texture coordinates {texcoords}")
		centre = (points[4][0] / FIXED_ONE, points[4][1] / FIXED_ONE)
		average = (
			sum(point[0] for point in points[:4]) / 4.0 / FIXED_ONE,
			sum(point[1] for point in points[:4]) / 4.0 / FIXED_ONE,
		)
		if abs(centre[0] - average[0]) > 0.01 or abs(centre[1] - average[1]) > 0.01:
			raise SystemExit(f"quad {quad_id} centre {centre} does not match its corners {average}")

		xs = [point[0] / FIXED_ONE for point in points[:4]]
		ys = [point[1] / FIXED_ONE for point in points[:4]]
		name, bounds = region_rects[tag]
		if min(xs) < bounds[0] or max(xs) > bounds[2] or min(ys) < bounds[1] or max(ys) > bounds[3]:
			raise SystemExit(
				f"quad {quad_id} of room {name} spans ({min(xs)},{min(ys)})-({max(xs)},{max(ys)}), "
				f"outside {bounds}"
			)
		per_region[tag] += 1

	# A room whose decoration collapsed to a single quad would pass every check
	# above, so each room needs a floor worth of geometry.
	for index, region in enumerate(REGIONS):
		if per_region[index] < 40:
			raise SystemExit(f"room {region['name']} has only {per_region[index]} quads")

	# Per region tile rule. This is the part that makes the rooms behave the way
	# the controller assumes: the table, the verification room and the language room
	# pin a character because there is no free tile in them, and the two walkable
	# rooms have a floor at REGION_Y + FLOOR_OFFSET with air above it, so a
	# character stands and can jump.
	for region in REGIONS:
		name = region["name"]
		origin_x, origin_y = region["origin"]
		x0, y0, x1, y1 = room_tiles(region["half_width"], origin_x)

		# Outer ring of the rectangle is solid for every room, including the top
		# row that acts as the ceiling.
		for y in range(y0, y1 + 1):
			for x in (x0, x1):
				if tile_index(x, y) != TILE_SOLID:
					raise SystemExit(f"{name} side wall tile ({x},{y}) is {tile_index(x, y)}, expected solid")
		for x in range(x0, x1 + 1):
			for y in (y0, y1):
				if tile_index(x, y) != TILE_SOLID:
					raise SystemExit(f"{name} top or bottom tile ({x},{y}) is {tile_index(x, y)}, expected solid")

		if name in ("table", "verification", "language"):
			# Every interior tile is solid, and no tile carries a spawn.
			for y in range(y0 + 1, y1):
				for x in range(x0 + 1, x1):
					if tile_index(x, y) != TILE_SOLID:
						raise SystemExit(f"{name} tile ({x},{y}) is {tile_index(x, y)}, expected solid")
					if tile_index(x, y) == SPAWN_TILE_INDEX:
						raise SystemExit(f"{name} tile ({x},{y}) carries a spawn, a fixed room has none")
			continue

		# The walkable rooms: the anchor tile is a spawn over air, the tile rows
		# below it are the solid floor, and everything else is air.
		span_x, span_y = tile_of(origin_x, origin_y)
		if tile_index(span_x, span_y) != SPAWN_TILE_INDEX:
			raise SystemExit(
				f"anchor of {name} at tile ({span_x},{span_y}) is "
				f"{tile_index(span_x, span_y)}, expected spawn {SPAWN_TILE_INDEX}"
			)
		for y in range(y0 + 1, y1):
			for x in range(x0 + 1, x1):
				value = tile_index(x, y)
				if y >= FLOOR_TILE_Y:
					expected = TILE_SOLID
				elif (x, y) == (span_x, span_y):
					expected = SPAWN_TILE_INDEX
				else:
					expected = TILE_AIR
				if value != expected:
					raise SystemExit(
						f"{name} tile ({x},{y}) is {value}, expected {expected} "
						f"(floor starts at row {FLOOR_TILE_Y})"
					)
		# The column above the spawn is air, so a jump has room.
		for y in range(span_y - 1, y0, -1):
			if tile_index(span_x, y) != TILE_AIR:
				raise SystemExit(f"{name} tile above the spawn ({span_x},{y}) is {tile_index(span_x, y)}, expected air")
		# The floor row must be solid all the way across, or the spawn would stand
		# on a hole.
		for x in range(x0 + 1, x1):
			if tile_index(x, FLOOR_TILE_Y) != TILE_SOLID:
				raise SystemExit(f"{name} floor tile ({x},{FLOOR_TILE_Y}) is not solid")

	if spawns != 2:
		raise SystemExit(f"map has {spawns} spawn tiles, expected exactly the two walkable room anchors")

	# Runtime agreement. Everything above reads the tile array with the generator's
	# own mapping; this block reads the same tiles the way the server will. A room
	# whose anchor maps to a different cell in the two views is the defect this
	# whole coordinate change exist to remove, so it is asserted per region and
	# against every corner of the room rectangle.
	for region in REGIONS:
		name = region["name"]
		origin_x, origin_y = region["origin"]
		span = tile_of(origin_x, origin_y)
		for convert in (runtime_tile_xy, runtime_pure_tile_xy):
			anchor = convert(origin_x, origin_y)
			if anchor != span:
				raise SystemExit(
					f"{name} anchor at world ({origin_x:g},{origin_y:g}) reads tile {anchor} at "
					f"runtime, generator wrote tile {span}"
				)
			for corner_x, corner_y in (
				(origin_x - region["half_width"], origin_y + WALL_TOP),
				(origin_x + region["half_width"] - 1.0, origin_y + WALL_TOP),
				(origin_x - region["half_width"], origin_y + FLOOR_BOTTOM),
				(origin_x + region["half_width"] - 1.0, origin_y + FLOOR_BOTTOM),
			):
				if convert(corner_x, corner_y) != tile_of(corner_x, corner_y):
					raise SystemExit(f"{name} corner ({corner_x:g},{corner_y:g}) is read at a different tile at runtime")

		# The anchor row has to be the ceiling row of the tile rectangle, and the
		# floor the server can stand on has to be exactly one tile below it.
		if origin_y + WALL_TOP != ROOM_TOP:
			raise SystemExit(f"{name} ceiling {origin_y + WALL_TOP:g} is not the tile ceiling {ROOM_TOP:g}")
		if name not in ("table", "verification", "language"):
			floor_top = origin_y + FLOOR_OFFSET
			if floor_top != (span[1] + 1) * TILE_SIZE:
				raise SystemExit(
					f"{name} floor {floor_top:g} is not tile row {span[1] + 1} of the tile grid"
				)
			if tile_at_world(origin_x, floor_top) != TILE_SOLID:
				raise SystemExit(f"{name} floor under the anchor is not solid at runtime")
			if tile_at_world(origin_x, origin_y) == TILE_SOLID:
				raise SystemExit(f"{name} anchor is solid at runtime, the character would be pinned")
		else:
			# A fixed room is pinned by geometry: the whole room, anchor included,
			# has to be solid at runtime or the tee could walk out of it.
			if tile_at_world(origin_x, origin_y) != TILE_SOLID:
				raise SystemExit(f"{name} anchor is not solid at runtime, the tee could move")
			for offset_x in (-region["half_width"], 0.0, region["half_width"] - 1.0):
				for offset_y in (WALL_TOP, TABLE_CY, FLOOR_BOTTOM):
					if tile_at_world(origin_x + offset_x, origin_y + offset_y) != TILE_SOLID:
						raise SystemExit(
							f"{name} area at ({origin_x + offset_x:g},{origin_y + offset_y:g}) is not solid at runtime"
						)

	interior_air = air
	print(
		f"map check: {num_items} items, {num_item_types} types, item bytes {item_size}, "
		f"data bytes {data_size}, tiles {MAP_WIDTH}x{MAP_HEIGHT}, quads {quad_count}"
	)
	print(f"map check: {solid} solid tiles, {interior_air} air tiles, {spawns} spawn tiles")
	print(
		"map check: "
		+ ", ".join(f"{region['name']} {per_region[index]} quads" for index, region in enumerate(REGIONS))
	)
	print("map check: rooms at tiles " + ", ".join(f"{name} {rect}" for name, rect in room_rects))
	print(f"map check: collision floor row {FLOOR_TILE_Y} (world y {REGION_Y + FLOOR_OFFSET:g}) in the walkable rooms")
	print(
		f"map check: {len(SOUND_MANIFEST)} embedded sounds, {len(BGM_LAYERS)} BGM layers, "
		f"{len(BGM_ENVELOPES)} rotation envelopes ({BGM_CYCLE_MS // 1000}s cycle), "
		f"{SOUND_RECT_WIDTH:g}x{SOUND_RECT_HEIGHT:g} boxes, closest pair "
		f"{min(abs(boxes[a][2] - boxes[b][2]) for a in range(len(boxes)) for b in range(a + 1, len(boxes)) if boxes[a][2] != boxes[b][2]):g} apart"
	)
	for region in REGIONS:
		origin_x, origin_y = region["origin"]
		tile_xy = tile_of(origin_x, origin_y)
		print(
			f"map check: {region['name']} origin ({origin_x:g},{origin_y:g}) reads tile {tile_xy} "
			f"by GetTile {runtime_tile_xy(origin_x, origin_y)} and GetPureMapIndex "
			f"{runtime_pure_tile_xy(origin_x, origin_y)}"
		)


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--out", required=True, help="output path, e.g. data/maps/doudizhu.map")
	parser.add_argument(
		"--deploy",
		"--deploy-to",
		dest="deploy",
		nargs="*",
		default=[],
		metavar="DIR",
		help="also copy the checked map to these directories (e.g. build/data/maps); "
		"only this flag copies, a plain run writes --out alone",
	)
	args = parser.parse_args()

	blob = build_map()
	check_map(blob)

	target = Path(args.out)
	target.parent.mkdir(parents=True, exist_ok=True)
	target.write_bytes(blob)
	digest = hashlib.sha256(blob).hexdigest()
	print(
		f"wrote {target} ({len(blob)} bytes, {MAP_WIDTH}x{MAP_HEIGHT} tiles, "
		f"{len(decoration_quads())} quads, {len(REGIONS)} rooms, sha256 {digest})"
	)

	for directory in args.deploy:
		destination = Path(directory) / target.name
		destination.parent.mkdir(parents=True, exist_ok=True)
		shutil.copyfile(target, destination)
		print(f"deployed {destination} ({destination.stat().st_size} bytes, sha256 {digest})")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
