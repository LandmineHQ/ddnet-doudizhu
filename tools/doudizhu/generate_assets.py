"""Generate the minimal Dou Dizhu skin atlas for the M1 presentation review.

DDNet classic skins are a single PNG per skin name, loaded from
``data/skins/<name>.png``. The engine slices that image with the sprite grid of
the ``skin`` sprite set (8 columns, 4 rows, verified in the generated
``client_data.cpp`` of the built client). Only the ``tee_body`` rectangle of the
atlas is visible for a tee whose body covers the whole card, so the card face is
drawn there:

    tee_body          x=0 y=0 w=3 h=3  -> pixels [0, W/2) x [0, 3H/4)
    tee_body_outline  x=3 y=0 w=3 h=3
    tee_foot          x=6 y=1 w=2 h=1
    tee_hand          x=6 y=0 w=1 h=1
    tee_eye_normal    x=2 y=3 w=1 h=1

Everything outside the body rectangle is left fully transparent so the feet,
hands and eyes cannot cover the card face.
"""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFont

# Atlas geometry, matching the skin sprite set (8x4 grid of 64x64 cells).
GRID_COLS = 8
GRID_ROWS = 4
CELL = 64
WIDTH = GRID_COLS * CELL  # 512
HEIGHT = GRID_ROWS * CELL  # 256

# Body rectangle: 3 cells wide, 3 cells tall, anchored at the top left.
BODY_W = 3 * CELL  # 192
BODY_H = 3 * CELL  # 192

SUITS = {
	"s": ("\u2660", (20, 20, 24)),  # spade
	"h": ("\u2665", (176, 24, 40)),  # heart
	"d": ("\u2666", (176, 24, 40)),  # diamond
	"c": ("\u2663", (20, 20, 24)),  # club
}

RANK_LABELS = {
	3: "3", 4: "4", 5: "5", 6: "6", 7: "7", 8: "8", 9: "9", 10: "10",
	11: "J", 12: "Q", 13: "K", 14: "A", 15: "2",
}

# Rank and suit keys exactly as the server spells them in
# src/game/server/doudizhu/cards.cpp:86-91 (`s_apRankSuffix`, `s_apSuitSuffix`).
# Every one of them needs an atlas: `FormatSkinName` derives the skin name from
# the dealt card, and a missing PNG makes the stock client fall back to the
# `default` tee, which is not readable as a card.
RANK_KEYS = ("3", "4", "5", "6", "7", "8", "9", "10", "j", "q", "k", "a", "2")
RANK_KEY_LABELS = {
	"3": "3", "4": "4", "5": "5", "6": "6", "7": "7", "8": "8", "9": "9",
	"10": "10", "j": "J", "q": "Q", "k": "K", "a": "A", "2": "2",
}
SUIT_KEYS = ("s", "h", "c", "d")

# 52 suited cards plus both jokers, in the order the server enumerates them.
ALL_CARD_KEYS = [f"{rank}{suit}" for suit in SUIT_KEYS for rank in RANK_KEYS] + ["jb", "jr"]


def load_font(size: int) -> ImageFont.FreeTypeFont:
	for candidate in (
		"C:/Windows/Fonts/arialbd.ttf",
		"C:/Windows/Fonts/seguisb.ttf",
		"C:/Windows/Fonts/DejaVuSans-Bold.ttf",
	):
		if Path(candidate).exists():
			return ImageFont.truetype(candidate, size)
	raise SystemExit("no usable bold font found")


def load_cjk_font(size: int) -> ImageFont.FreeTypeFont:
	for candidate in (
		"C:/Windows/Fonts/msyhbd.ttc",
		"C:/Windows/Fonts/Dengb.ttf",
		"C:/Windows/Fonts/simhei.ttf",
		"/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
		"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
	):
		if Path(candidate).exists():
			return ImageFont.truetype(candidate, size)
	raise SystemExit("no usable bold CJK font found")


def blank_atlas() -> Image.Image:
	# Fully transparent everywhere: the card only occupies the body rectangle.
	return Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))


def rounded_card(draw: ImageDraw.ImageDraw, box, fill, outline, width=3, radius=14) -> None:
	draw.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def draw_card_face(rank_key: str) -> Image.Image:
	img = blank_atlas()
	draw = ImageDraw.Draw(img)

	box = (2, 2, BODY_W - 3, BODY_H - 3)
	rounded_card(draw, box, (250, 250, 246, 255), (40, 40, 46, 255), width=4, radius=16)

	if rank_key in ("jb", "jr"):
		# Jokers: one large label and a small suit mark.
		red = rank_key == "jr"
		color = (176, 24, 40) if red else (20, 20, 24)
		label = "RJ" if red else "BJ"
		font_big = load_font(74)
		draw.text((BODY_W // 2, BODY_H // 2 - 18), label, font=font_big, fill=color, anchor="mm")
		font_small = load_font(26)
		draw.text((BODY_W // 2, BODY_H // 2 + 62), "JOKER", font=font_small, fill=color, anchor="mm")
		return img

	rank = rank_key[:-1]
	suit_key = rank_key[-1]
	if rank not in RANK_KEY_LABELS or suit_key not in SUITS:
		raise SystemExit(f"unknown card key: {rank_key}")
	glyph, color = SUITS[suit_key]
	label = RANK_KEY_LABELS[rank]

	# `10` is two glyphs wide, so it needs a smaller face than one digit.
	two_glyphs = len(label) == 2
	font_rank = load_font(44 if two_glyphs else 56)
	font_suit = load_font(40)
	font_center = load_font(68 if two_glyphs else 88)
	font_center_suit = load_font(60)

	# Top left corner: rank above suit.
	draw.text((18, 8), label, font=font_rank, fill=color, anchor="la")
	draw.text((18, 66), glyph, font=font_suit, fill=color, anchor="la")

	# Centre: rank and suit, stacked and readable at tee size.
	draw.text((BODY_W // 2 + 8, BODY_H // 2 - 34), label, font=font_center, fill=color, anchor="mm")
	draw.text((BODY_W // 2 + 8, BODY_H // 2 + 52), glyph, font=font_center_suit, fill=color, anchor="mm")
	return img


def draw_card_back() -> Image.Image:
	img = blank_atlas()
	draw = ImageDraw.Draw(img)

	box = (2, 2, BODY_W - 3, BODY_H - 3)

	# The lattice goes on its own layer and is clipped to the rounded card. Drawn
	# straight onto the atlas, the diagonal lines run past the 192x192 body
	# rectangle and land in the neighbouring `tee_body_outline` sprite cell, which
	# the client does sample, so the stray pixels would show as lines beside the
	# card instead of disappearing with the transparent margin.
	lattice = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
	ldraw = ImageDraw.Draw(lattice)
	step = 24
	for offset in range(-BODY_H, BODY_W + BODY_H, step):
		ldraw.line([(offset, 6), (offset + BODY_H, BODY_H - 6)], fill=(64, 100, 168, 255), width=2)
		ldraw.line([(offset, BODY_H - 6), (offset + BODY_H, 6)], fill=(64, 100, 168, 255), width=2)

	clip = Image.new("L", (WIDTH, HEIGHT), 0)
	ImageDraw.Draw(clip).rounded_rectangle(box, radius=16, fill=255)

	draw.rounded_rectangle(box, radius=16, fill=(24, 46, 96, 255))
	img.paste(lattice, (0, 0), ImageChops.multiply(clip, lattice.split()[3]))
	draw.rounded_rectangle(box, radius=16, outline=(232, 236, 244, 255), width=4)

	draw.rounded_rectangle((BODY_W // 2 - 44, BODY_H // 2 - 26, BODY_W // 2 + 44, BODY_H // 2 + 26),
		radius=8, fill=(24, 46, 96, 255), outline=(232, 236, 244, 255), width=3)
	font = load_font(26)
	draw.text((BODY_W // 2, BODY_H // 2), "DDZ", font=font, fill=(232, 236, 244, 255), anchor="mm")
	return img


BUTTON_LABELS = (
	"ready",
	"bid1",
	"bid2",
	"bid3",
	"nobid",
	"rob",
	"norob",
	"show",
	"noshow",
	"double",
	"play",
	"pass",
	# Lobby switches above the other seats. The skin states what the seat is
	# now, so a click that turns the seat into a bot shows AI on the next frame.
	"ai",
	"human",
	# Lobby buttons. The resource room lists every skin the table uses, so these
	# have to exist as skins as well.
	"skins",
	"join",
	"exit",
	# Room flow buttons: LOAD starts the skin reveal in the resource room, JOIN
	# and SPECTATE sit beside the lobby table, LEAVE returns from either view.
	# The order and the spelling have to match `s_apButtonLabels` in
	# src/game/server/doudizhu/resources.cpp exactly; the unit tests compare the
	# two lists.
	"load",
	"spectate",
	"leave",
	# Verification room: VERIFY sits where JOIN used to, CONFIRM submits the
	# ordered card selection.
	"verify",
	"confirm",
	# A hint offers one play that can follow the previous one. It is a button of
	# the table, so it needs a skin like every other action.
	"hint",
	# Delegated-mode toggle and throwable item menu entries.
	"auto",
	"resume",
)

# Chinese labels for the same 23 actions, rendered into `ddz1_button_zh_<label>`.
# The key order matches BUTTON_LABELS exactly.
BUTTON_LABELS_ZH = {
	"ready": "准备",
	"bid1": "1分",
	"bid2": "2分",
	"bid3": "3分",
	"nobid": "不叫",
	"rob": "抢地主",
	"norob": "不抢",
	"show": "明牌",
	"noshow": "不明牌",
	"double": "加倍",
	"play": "出牌",
	"pass": "不出",
	"ai": "人机",
	"human": "真人",
	"skins": "皮肤",
	"join": "加入",
	"exit": "退出",
	"load": "加载",
	"spectate": "旁观",
	"leave": "离开",
	"verify": "验证",
	"confirm": "确认",
	"hint": "提示",
	"auto": "托管",
	"resume": "恢复",
}
assert tuple(BUTTON_LABELS_ZH.keys()) == BUTTON_LABELS, "Chinese button labels must match BUTTON_LABELS"

# Shared language-neutral throwable item skins, in manifest order after the
# empty button frame and before the labelled buttons.
SHARED_ITEM_SKINS = ("ddz1_item_egg", "ddz1_item_tomato")

# The server's manifest is the source of truth: 54 card faces, the back, the fully
# transparent label skin, the empty frame, two shared item skins, one labelled
# button per label above in English and one Chinese counterpart per label.
RESOURCE_SKIN_COUNT = 54 + 1 + 1 + 1 + len(SHARED_ITEM_SKINS) + 2 * len(BUTTON_LABELS)

assert RESOURCE_SKIN_COUNT == 109, "resources.h RESOURCE_SKIN_COUNT must match this list"


def draw_button(label: str = "") -> Image.Image:
	img = blank_atlas()
	draw = ImageDraw.Draw(img)

	box = (10, 26, BODY_W - 11, BODY_H - 27)
	rounded_card(draw, box, (32, 34, 40, 240), (246, 214, 96, 255), width=5, radius=18)
	if label:
		# The tee that carries this skin has an empty display name, so the label
		# has to live in the sprite. It is drawn in the body area only, because
		# the surrounding sprite cells are sampled as the tee body outline.
		font = load_font(46 if len(label) <= 5 else 38)
		draw.text((BODY_W // 2, BODY_H // 2), label.upper(), font=font, fill=(246, 214, 96, 255), anchor="mm")
	return img


def draw_button_zh(text: str) -> Image.Image:
	img = blank_atlas()
	draw = ImageDraw.Draw(img)

	box = (10, 26, BODY_W - 11, BODY_H - 27)
	rounded_card(draw, box, (32, 34, 40, 240), (246, 214, 96, 255), width=5, radius=18)
	if text:
		size = 58 if len(text) <= 2 else 44
		max_width = 150
		while size > 20:
			font = load_cjk_font(size)
			left, top, right, bottom = draw.textbbox((0, 0), text, font=font)
			if right - left <= max_width and bottom - top <= 110:
				break
			size -= 2
		draw.text((BODY_W // 2, BODY_H // 2), text, font=font, fill=(246, 214, 96, 255), anchor="mm")
	return img


def draw_item(kind: str) -> Image.Image:
	img = blank_atlas()
	draw = ImageDraw.Draw(img)
	cx, cy = BODY_W // 2, BODY_H // 2
	if kind == "egg":
		# White oval with a pale yellow yolk highlight and a shell-crack zigzag.
		draw.ellipse((cx - 66, cy - 82, cx + 66, cy + 82), fill=(250, 246, 232, 255), outline=(120, 108, 88, 255), width=5)
		draw.ellipse((cx - 30, cy - 58, cx + 6, cy - 22), fill=(255, 240, 180, 255))
		draw.line([(cx - 54, cy - 12), (cx - 32, cy + 12), (cx - 8, cy - 8), (cx + 16, cy + 18), (cx + 42, cy - 6)], fill=(120, 108, 88, 255), width=4)
		return img
	# Tomato: red round fruit with a green star-shaped calyx on top.
	draw.ellipse((cx - 76, cy - 68, cx + 76, cy + 84), fill=(206, 38, 34, 255), outline=(110, 18, 18, 255), width=5)
	draw.polygon([(cx, cy - 84), (cx - 42, cy - 55), (cx - 22, cy - 26), (cx, cy - 48), (cx + 22, cy - 26), (cx + 42, cy - 55)],
		fill=(44, 142, 54, 255), outline=(20, 78, 30, 255))
	draw.line([(cx, cy - 86), (cx, cy - 58)], fill=(20, 78, 30, 255), width=6)
	return img


def write_skin(target_dir: Path, name: str, image: Image.Image) -> Path:
	target_dir.mkdir(parents=True, exist_ok=True)
	path = target_dir / f"{name}.png"
	image.save(path, "PNG")
	return path


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--out", required=True, help="skin directory, e.g. build-client/data/skins")
	parser.add_argument(
		"--cards",
		default="",
		help="comma separated card keys such as 3s (three of spades) or jb/jr; "
		"empty together with --all generates the full deck",
	)
	parser.add_argument(
		"--all",
		action="store_true",
		help="generate all 54 card faces (52 suited cards plus both jokers)",
	)
	args = parser.parse_args()

	target = Path(args.out)
	written = []

	written.append(write_skin(target, "ddz1_back", draw_card_back()))
	# The identity plate of an opponent is drawn with a fully transparent skin: the
	# tee body must not cover the table, so only the name plate is visible. It is
	# the same 512x256 atlas with an empty alpha channel.
	written.append(write_skin(target, "ddz1_transparent", blank_atlas()))
	written.append(write_skin(target, "ddz1_button", draw_button()))
	written.append(write_skin(target, "ddz1_item_egg", draw_item("egg")))
	written.append(write_skin(target, "ddz1_item_tomato", draw_item("tomato")))
	for label in BUTTON_LABELS:
		written.append(write_skin(target, f"ddz1_button_{label}", draw_button(label)))
	for label in BUTTON_LABELS:
		written.append(write_skin(target, f"ddz1_button_zh_{label}", draw_button_zh(BUTTON_LABELS_ZH[label])))

	requested = [part.strip() for part in args.cards.split(",") if part.strip()]
	if args.all or not requested:
		requested = list(ALL_CARD_KEYS)

	for key in requested:
		written.append(write_skin(target, f"ddz1_{key}", draw_card_face(key)))

	for path in written:
		print(path)
	print(f"generated {len(written)} skin files into {target}")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())
