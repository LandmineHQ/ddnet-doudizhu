"""Render the documentation illustrations as SVG and PNG.

The site needs five diagrams that share one visual language: an overview on the
front page, and one each for the room flow, the per client projection, the bot
decision and the container layout. They are drawings, not screenshots: every
box, arrow and card is generated here, so a change in the documented behaviour
can be carried into the picture by editing this file and rerunning it.

Two properties keep the result maintainable:

* the generator is the single source of the text, so a label is never edited in
  five places, and the SVG is committed as well so the picture can be inspected
  or reused without running this script;
* the labels are converted to outlines from a subset of Noto Sans CJK SC, so the
  picture looks the same on a machine with no CJK font and the PNG does not
  depend on the renderer's font stack.

Every label is measured against the glyph outlines before anything is written:
a label that leaves the page, or that runs into another label, is an error. That
check needs no eyes and no image library, so a crowded corner is caught on the
machine that drew it.

The PNG is produced by a headless Chromium at an exact 1440x760 viewport. Two
browsers never antialias identically, so `--check` compares the committed PNG
with a fresh render pixel by pixel and allows a small fraction of slightly
different pixels; it fails on a moved box, a changed label or a missing file.
The pixel comparison covers rendering drift; the label audit covers placement.

Rendering is not part of the normal documentation build. `--check-committed`
validates the committed SVG sources and PNGs with the standard library only, so a
site build needs neither a browser nor fontTools. The `render-docs-art.yml`
workflow owns the browser: it runs only when `svg/` changes, writes the figures
and commits them, and the commit it produces is what the site publishes.

Usage:
    python svg/render_docs_art.py                    # write SVG and PNG
    python svg/render_docs_art.py --check            # rerender and compare
    python svg/render_docs_art.py --check-svg        # generator versus committed SVG
    python svg/render_docs_art.py --check-committed  # no browser, no fontTools
"""

from __future__ import annotations

import argparse
import math
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zlib

try:
    from fontTools.pens.boundsPen import BoundsPen
    from fontTools.pens.svgPathPen import SVGPathPen
    from fontTools.ttLib import TTFont

    HAVE_FONTTOOLS = True
except ImportError:  # pragma: no cover - depends on the machine
    HAVE_FONTTOOLS = False

ROOT = pathlib.Path(__file__).resolve().parents[1]
ART_DIR = ROOT / "docs" / "art"
IMAGE_DIR = ROOT / "docs" / "public" / "images"
FONT_PATH = pathlib.Path(__file__).resolve().parent / "NotoSansSC-Subset.otf"

# `--check-committed` runs in the ordinary site build, where fontTools is not
# installed: it must never touch the outline machinery. Only drawing text and
# `--check` do, and those report the missing package instead of failing on import.
FONTTOOLS_HINT = "fontTools is required to draw text: python -m pip install fonttools"

WIDTH = 1440
HEIGHT = 760

PAPER = "#F3F1EB"
CARD = "#FCFBF7"
GREEN = "#2F6F4F"
GREEN_LIGHT = "#E2ECE3"
RED = "#B95E48"
RED_LIGHT = "#F1E0D9"
SLATE = "#5D7478"
SLATE_LIGHT = "#E4EAEA"
INK = "#263D35"
MUTED = "#64736B"
LINE = "#CDD6CE"

TITLE = 44
SUBTITLE = 23
HEADING = 26
BODY = 21
SMALL = 18
TINY = 15

# Tolerance for `--check`: browsers differ in antialiasing, never in layout.
# A moved box or a changed label changes far more than this share of pixels.
PIXEL_DIFF_LIMIT = 0.012
PIXEL_DIFF_STEP = 24

# Every label keeps this much clear space to the page edge.
MARGIN = 64

# Filled by `text()` while a diagram is built, drained by `audit_labels()`.
LABELS: list[tuple[str, float, float, float]] = []


class DiagramError(Exception):
    """A diagram cannot be rendered as requested."""


# --------------------------------------------------------------------------
# Text as outlines
# --------------------------------------------------------------------------


class Outliner:
    """Convert label text to SVG paths with the bundled font subset."""

    def __init__(self, font_path: pathlib.Path) -> None:
        if not HAVE_FONTTOOLS:
            raise DiagramError(FONTTOOLS_HINT)
        if not font_path.is_file():
            raise DiagramError(f"the font subset is missing: {font_path}")
        self.font = TTFont(str(font_path))
        self.cmap = self.font.getBestCmap()
        self.glyphs = self.font.getGlyphSet()
        self.units = self.font["head"].unitsPerEm
        self.advances = self.font["hmtx"].metrics
        self.ink: dict[tuple[str, float], tuple[float, float, float, float] | None] = {}

    def ink_box(self, char: str, size: float) -> tuple[float, float, float, float] | None:
        """One glyph's ink extent around the baseline, y pointing down."""
        key = (char, size)
        if key not in self.ink:
            bounds = None
            name = self.cmap.get(ord(char))
            if name is not None:
                pen = BoundsPen(self.glyphs)
                self.glyphs[name].draw(pen)
                if pen.bounds:
                    x_min, y_min, x_max, y_max = pen.bounds
                    scale = size / self.units
                    bounds = (x_min * scale, -y_max * scale, x_max * scale, -y_min * scale)
            self.ink[key] = bounds
        return self.ink[key]

    def measure(self, value: str, size: float) -> tuple[float, float, float, float] | None:
        """The ink extent of `value` from its origin, in user units."""
        x_min = y_min = math.inf
        x_max = y_max = -math.inf
        pen_x = 0.0
        for char in value:
            box = self.ink_box(char, size)
            if box:
                x_min = min(x_min, pen_x + box[0])
                x_max = max(x_max, pen_x + box[2])
                y_min = min(y_min, box[1])
                y_max = max(y_max, box[3])
            name = self.cmap.get(ord(char))
            pen_x += self.advances[name][0] * size / self.units if name else size * 0.5
        if x_min is math.inf:
            return None
        return x_min, y_min, x_max, y_max

    def path(self, text: str, size: float) -> tuple[str, float]:
        """Return the outline of `text` and its advance width in user units."""
        missing = sorted({char for char in text if char.strip() and ord(char) not in self.cmap})
        if missing:
            raise DiagramError(f"the font subset has no glyph for {missing!r}")
        scale = size / self.units
        parts: list[str] = []
        pen_x = 0.0
        for char in text:
            code = ord(char)
            if code not in self.cmap:
                pen_x += self.units * 0.5
                continue
            name = self.cmap[code]
            pen = SVGPathPen(self.glyphs)
            self.glyphs[name].draw(pen)
            commands = pen.getCommands()
            if commands:
                parts.append(
                    f'<path transform="translate({pen_x * scale:.3f} 0) '
                    f'scale({scale:.6f} {-scale:.6f})" d="{commands}"/>'
                )
            pen_x += self.advances[name][0]
        return "".join(parts), pen_x * scale


def text(
    outliner: Outliner,
    x: float,
    y: float,
    value: str,
    size: float,
    fill: str,
    anchor: str = "start",
) -> str:
    """Place one line of outlined text; `y` is the baseline."""
    if not value:
        return ""
    outline, advance = outliner.path(value, size)
    offset = {"start": 0.0, "middle": -advance / 2, "end": -advance}[anchor]
    LABELS.append((value, x + offset, y, size))
    return f'<g fill="{fill}" transform="translate({x + offset:.2f} {y:.2f})">{outline}</g>'


def lines(
    outliner: Outliner,
    x: float,
    y: float,
    values: list[str],
    size: float,
    fill: str,
    leading: float,
    anchor: str = "start",
) -> str:
    return "".join(
        text(outliner, x, y + index * leading, value, size, fill, anchor)
        for index, value in enumerate(values)
    )


# --------------------------------------------------------------------------
# Shared shapes
# --------------------------------------------------------------------------


def rect(
    x: float,
    y: float,
    w: float,
    h: float,
    fill: str,
    stroke: str | None = None,
    rx: float = 18,
    width: float = 1.5,
) -> str:
    edge = f' stroke="{stroke}" stroke-width="{width}"' if stroke else ""
    return f'<rect x="{x:.2f}" y="{y:.2f}" width="{w:.2f}" height="{h:.2f}" rx="{rx}" fill="{fill}"{edge}/>'


def line(x1: float, y1: float, x2: float, y2: float, stroke: str, width: float = 2, dash: str | None = None) -> str:
    extra = f' stroke-dasharray="{dash}"' if dash else ""
    return (
        f'<line x1="{x1:.2f}" y1="{y1:.2f}" x2="{x2:.2f}" y2="{y2:.2f}" '
        f'stroke="{stroke}" stroke-width="{width}"{extra}/>'
    )


def arrow(x1: float, y1: float, x2: float, y2: float, stroke: str, width: float = 2.4) -> str:
    """A straight arrow with a solid head, pointing at (x2, y2)."""
    angle = math.atan2(y2 - y1, x2 - x1)
    length, spread = 13.0, 0.40
    head = [
        (x2, y2),
        (x2 - length * math.cos(angle - spread), y2 - length * math.sin(angle - spread)),
        (x2 - length * math.cos(angle + spread), y2 - length * math.sin(angle + spread)),
    ]
    points = " ".join(f"{px:.2f},{py:.2f}" for px, py in head)
    tail_x = x2 - (length - 2) * math.cos(angle)
    tail_y = y2 - (length - 2) * math.sin(angle)
    return (
        f'<line x1="{x1:.2f}" y1="{y1:.2f}" x2="{tail_x:.2f}" y2="{tail_y:.2f}" '
        f'stroke="{stroke}" stroke-width="{width}"/>'
        f'<polygon points="{points}" fill="{stroke}"/>'
    )


def card(x: float, y: float, w: float, h: float, accent: str | None = None) -> str:
    body = rect(x, y, w, h, CARD, LINE, rx=20)
    if accent:
        body += rect(x, y, 7, h, accent, rx=3.5)
    return body


def dot(x: float, y: float, r: float, fill: str) -> str:
    return f'<circle cx="{x:.2f}" cy="{y:.2f}" r="{r}" fill="{fill}"/>'


def playing_card(
    x: float,
    y: float,
    w: float,
    h: float,
    rank: str,
    suit: str,
    outliner: Outliner,
) -> str:
    """A schematic card face: rank in the corner, suit below it."""
    colour = RED if suit in ("\u2665", "\u2666") else INK
    inner = rect(x, y, w, h, CARD, LINE, rx=9, width=1.4)
    inner += text(outliner, x + w * 0.16, y + h * 0.46, rank, h * 0.34, colour)
    inner += text(outliner, x + w * 0.16, y + h * 0.80, suit, h * 0.26, colour)
    return inner


def card_back(x: float, y: float, w: float, h: float) -> str:
    """A card facing away: the shape and the green field, no rank."""
    body = rect(x, y, w, h, GREEN_LIGHT, GREEN, rx=9, width=1.4)
    body += rect(x + w * 0.16, y + h * 0.12, w * 0.68, h * 0.76, "none", GREEN, rx=6, width=1.0)
    body += line(x + w * 0.34, y + h * 0.30, x + w * 0.34, y + h * 0.70, GREEN, 1.0)
    body += line(x + w * 0.66, y + h * 0.30, x + w * 0.66, y + h * 0.70, GREEN, 1.0)
    return body


def tee(x: float, y: float, r: float, fill: str) -> str:
    """A schematic DDNet tee: round head, rounded body, two eyes."""
    return (
        f'<circle cx="{x:.2f}" cy="{y - r * 0.52:.2f}" r="{r * 0.44:.2f}" fill="{fill}"/>'
        f'<rect x="{x - r * 0.42:.2f}" y="{y - r * 0.02:.2f}" width="{r * 0.84:.2f}" '
        f'height="{r * 0.92:.2f}" rx="{r * 0.34:.2f}" fill="{fill}"/>'
        f'<circle cx="{x - r * 0.15:.2f}" cy="{y - r * 0.58:.2f}" r="{r * 0.075:.2f}" fill="{CARD}"/>'
        f'<circle cx="{x + r * 0.15:.2f}" cy="{y - r * 0.58:.2f}" r="{r * 0.075:.2f}" fill="{CARD}"/>'
    )


def frame(title: str, description: str, body: list[str], caption: str) -> str:
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{HEIGHT}" '
        f'viewBox="0 0 {WIDTH} {HEIGHT}" role="img">'
        f"<title>{title}</title><desc>{description}</desc>"
        f'{rect(0, 0, WIDTH, HEIGHT, PAPER, rx=0)}'
        f"{''.join(body)}{caption}</svg>\n"
    )


def header(outliner: Outliner, eyebrow: str, title: str, note: str) -> list[str]:
    return [
        text(outliner, 80, 92, eyebrow, TINY, GREEN),
        text(outliner, 80, 146, title, TITLE, INK),
        text(outliner, 80, 188, note, SUBTITLE, MUTED),
    ]


def footer(outliner: Outliner, note: str) -> str:
    return (
        line(80, HEIGHT - 68, WIDTH - 80, HEIGHT - 68, LINE, 1.4)
        + text(outliner, 80, HEIGHT - 34, note, TINY, MUTED)
    )


# --------------------------------------------------------------------------
# Diagrams
# --------------------------------------------------------------------------


def overview(outliner: Outliner) -> str:
    """Clients on the left, the authoritative session in the middle, projections right."""
    body = header(
        outliner,
        "OVERVIEW",
        "未修改的 DDNet 客户端，服务端权威的斗地主",
        "客户端只提交点击；牌局、手牌与阶段都在服务端，桌面按视角单独生成",
    )

    body.append(card(80, 232, 348, 300, SLATE))
    body.append(text(outliner, 112, 276, "DDNet 0.6 客户端", HEADING, INK))
    body.append(lines(outliner, 112, 312, ["不修改源码，不重新编译；", "使用与构建协议兼容的客户端。"], SMALL, MUTED, 27))
    for index, (label, colour) in enumerate((("玩家 A", GREEN), ("玩家 B", GREEN), ("旁观者", SLATE))):
        top = 372 + index * 50
        body.append(tee(140, top + 12, 25, colour))
        body.append(text(outliner, 184, top + 20, label, BODY, INK))

    body.append(card(468, 232, 372, 300, GREEN))
    body.append(text(outliner, 500, 276, "服务端权威", HEADING, INK))
    body.append(lines(outliner, 500, 312, ["规则判定、手牌、阶段、", "倍数与结算都在这里。"], SMALL, MUTED, 27))
    for index, label in enumerate(("CTableSession 持有牌局", "rules.cpp 判定牌型", "CGameController 翻译输入")):
        top = 372 + index * 44
        body.append(rect(500, top, 308, 34, GREEN_LIGHT, rx=8))
        body.append(text(outliner, 514, top + 24, label, TINY, GREEN))

    body.append(card(880, 232, 480, 300, RED))
    body.append(text(outliner, 912, 276, "逐客户端桌面", HEADING, INK))
    body.append(lines(outliner, 912, 312, ["同一副牌，不同的可见信息；", "仍是原有快照对象。"], SMALL, MUTED, 27))
    seats = (("自己", "看到手牌", GREEN, True), ("对手", "只看到牌数", SLATE, False), ("旁观", "三方牌数", SLATE, False))
    for index, (who, what, colour, show_hand) in enumerate(seats):
        left = 912 + index * 148
        body.append(rect(left, 366, 136, 146, CARD, LINE, rx=14))
        body.append(text(outliner, left + 14, 394, who, TINY, colour))
        for card_index in range(3):
            card_x = left + 14 + card_index * 27
            if show_hand:
                body.append(playing_card(card_x, 408, 44, 64, ("7", "K", "A")[card_index], "\u2660", outliner))
            else:
                body.append(card_back(card_x, 408, 44, 64))
        body.append(text(outliner, left + 14, 498, what, TINY, MUTED))

    body.append(arrow(428, 340, 464, 340, SLATE))
    body.append(text(outliner, 428, 324, "输入", TINY, SLATE))
    body.append(arrow(840, 340, 876, 340, GREEN))
    body.append(text(outliner, 840, 324, "投影", TINY, GREEN))

    body.append(rect(80, 570, 1280, 62, CARD, LINE, rx=16))
    body.append(
        text(
            outliner,
            108,
            608,
            "投影写成 ClientInfo / PlayerInfo / Character / DDNetCharacter 四类对象，客户端按原有规则绘制",
            TINY,
            INK,
        )
    )

    return frame(
        "DDNet 斗地主服务端总览",
        "未修改的 DDNet 0.6 客户端把点击提交给服务端；服务端持有牌局，并为每个客户端生成各自的桌面投影。",
        body,
        footer(outliner, "示意图，不是客户端截图；牌面与按钮都是投影位置上的快照对象。"),
    )


def room_flow(outliner: Outliner) -> str:
    """Rooms in a row, then the session state chain below."""
    body = header(
        outliner,
        "ROOM FLOW",
        "从连接到结算：四个房间，一条单向阶段链",
        "验证在进入大厅之前；牌局阶段在大厅之后，两者是不同的状态机",
    )

    rooms = (
        ("RESOURCE", "材质房间", "点 LOAD 后开始加载", GREEN),
        ("VERIFICATION", "验证房间", "验证通过才进大厅", RED),
        ("LOBBY", "大厅", "READY 后发牌", GREEN),
        ("SEATED", "牌桌", "按阶段按钮操作", GREEN),
    )
    width, gap = 288, 40
    for index, (key, title, note, colour) in enumerate(rooms):
        x = 80 + index * (width + gap)
        body.append(card(x, 236, width, 168, colour))
        body.append(text(outliner, x + 26, 272, key, TINY, colour))
        body.append(text(outliner, x + 26, 306, title, HEADING, INK))
        body.append(text(outliner, x + 26, 344, note, SMALL, MUTED))
        if index < len(rooms) - 1:
            body.append(arrow(x + width + 6, 320, x + width + gap - 6, 320, SLATE))
        else:
            body.append(text(outliner, x + 26, 378, "手牌、牌数与阶段按钮", TINY, MUTED))

    body.append(rect(1120, 428, 240, 52, SLATE_LIGHT, rx=14))
    body.append(dot(1150, 454, 6, SLATE))
    body.append(text(outliner, 1168, 461, "SPECTATOR", TINY, SLATE))
    body.append(line(1240, 404, 1240, 428, SLATE, 2, "4 5"))

    body.append(text(outliner, 80, 546, "牌局阶段", BODY, INK))
    states = ("LOBBY", "BIDDING", "ROBBING", "REVEAL", "PLAYING", "SETTLEMENT")
    state_width, state_gap = 176, 24
    for index, name in enumerate(states):
        x = 80 + index * (state_width + state_gap)
        body.append(rect(x, 570, state_width, 54, CARD, LINE, rx=12))
        body.append(text(outliner, x + state_width / 2, 604, name, TINY, INK, anchor="middle"))
        if index < len(states) - 1:
            body.append(arrow(x + state_width + 3, 597, x + state_width + state_gap - 3, 597, GREEN))
    body.append(line(1318, 624, 1318, 648, GREEN, 1.8))
    body.append(line(1318, 648, 168, 648, GREEN, 1.8))
    body.append(arrow(168, 650, 168, 626, GREEN, 1.8))
    body.append(text(outliner, 1080, 638, "回到大厅，座位保留", TINY, GREEN))

    return frame(
        "房间流程与牌局阶段",
        "客户端依次经过材质房间、验证房间、大厅与牌桌；牌局从叫分到结算单向推进，结算后回到大厅。",
        body,
        footer(outliner, "验证失败整体重洗候选与验证码，不锁死玩家；旁观者使用同一张桌子的几何。"),
    )


def projection(outliner: Outliner) -> str:
    """One session, three viewers, three different projections."""
    body = header(
        outliner,
        "PROJECTION",
        "一份牌局，按观看者生成三份桌面",
        "相对座位决定几何，手牌可见性决定内容，朝向按视角换算",
    )

    body.append(card(80, 236, 320, 384, GREEN))
    body.append(text(outliner, 112, 280, "CTableSession", HEADING, INK))
    body.append(lines(outliner, 112, 314, ["唯一持有牌局状态：", "座位、手牌、当前出牌、", "阶段、倍数、得分。"], SMALL, MUTED, 26))
    for index, label in enumerate(("Bid / Rob / Reveal", "Play / Pass / Double", "Ready")):
        top = 408 + index * 46
        body.append(rect(112, top, 256, 34, GREEN_LIGHT, rx=8))
        body.append(text(outliner, 126, top + 24, label, TINY, GREEN))
    body.append(text(outliner, 112, 578, "AI 与真人走同一入口", TINY, GREEN))
    body.append(text(outliner, 112, 602, "校验失败返回错误，状态不变", TINY, MUTED))

    viewers = (
        ("座位 0 的视角", "自己在下方，手牌展开；两个对手在上方", GREEN, True),
        ("座位 1 的视角", "同一牌局，换人坐在下方，朝向随之旋转", SLATE, True),
        ("旁观视角", "没有手牌；三个方向都只显示牌数", SLATE, False),
    )
    for index, (title, note, colour, show_hand) in enumerate(viewers):
        top = 236 + index * 132
        body.append(card(468, top, 424, 116, colour))
        body.append(text(outliner, 498, top + 34, title, BODY, INK))
        body.append(text(outliner, 498, top + 62, note, TINY, MUTED))
        for card_index in range(4):
            card_x = 498 + card_index * 25
            if show_hand:
                body.append(playing_card(card_x, top + 74, 40, 34, ("5", "8", "J", "2")[card_index], "\u2666", outliner))
            else:
                body.append(card_back(card_x, top + 74, 40, 34))

    body.append(arrow(404, 330, 464, 330, GREEN))
    body.append(arrow(404, 462, 464, 462, GREEN))
    body.append(arrow(404, 594, 464, 594, GREEN))

    body.append(card(932, 236, 428, 384, RED))
    body.append(text(outliner, 964, 280, "每个视角一份 CProjection", BODY, INK))
    rules = (
        ("相对座位", ["RelativeSeat 以观看者座位为基准；", "旁观时等于绝对座位。"]),
        ("手牌", ["只有 SEATED 且相对座位为 0", "才生成手牌投影。"]),
        ("朝向", ["LookDirection 把绝对朝向换算", "到观看者坐标系。"]),
        ("id 空间", ["CVisualId 分段复用，COUNT ≤", "MAX_CLIENTS 有静态断言兜底。"]),
    )
    for index, (name, detail) in enumerate(rules):
        top = 308 + index * 78
        body.append(text(outliner, 964, top + 18, name, TINY, RED))
        body.append(lines(outliner, 964, top + 44, detail, TINY, MUTED, 21))

    return frame(
        "逐客户端投影",
        "服务端为每个观看者单独生成投影：相对座位改变几何，手牌可见性改变内容，朝向按视角换算，全部写成原有快照对象。",
        body,
        footer(outliner, "没有修改协议，也没有扩展客户端；差异只来自每个客户端收到的那一份快照。"),
    )


def bot_decision(outliner: Outliner) -> str:
    """Shared entry points, the two levels and the fallback."""
    body = header(
        outliner,
        "BOT DECISION",
        "两档 AI 共用同一套入口",
        "叫分、抢地主、明牌共用强度估计；只有出牌阶段按档位替换决策",
    )

    body.append(card(80, 236, 356, 200, GREEN))
    body.append(text(outliner, 112, 278, "共同的入口", BODY, INK))
    for index, step in enumerate(("CBotObservation 只读观测", "ChooseBotAction() 返回动作", "经带校验的入口应用到牌局")):
        top = 300 + index * 44
        body.append(rect(112, top, 292, 32, GREEN_LIGHT, rx=8))
        body.append(text(outliner, 126, top + 22, step, TINY, GREEN))

    body.append(card(80, 470, 356, 130, SLATE))
    body.append(text(outliner, 112, 508, "50 tick 的等待", BODY, INK))
    body.append(lines(outliner, 112, 538, ["CBotThinkGate 在决定与应用之间等 1 秒，", "让玩家看清动作；不是计算时限。"], TINY, MUTED, 22))

    body.append(arrow(440, 336, 476, 336, SLATE))

    body.append(card(476, 236, 404, 200, SLATE))
    body.append(text(outliner, 508, 278, "基础档   level 0", BODY, INK))
    body.append(lines(outliner, 508, 310, ["EstimateRemainingPlays 估计剩余手数", "结构评估与控牌奖励叠加", "枚举合法回应，取分数最高者"], TINY, MUTED, 24))
    body.append(text(outliner, 508, 412, "不推断对手手牌", TINY, SLATE))

    body.append(card(920, 236, 440, 200, RED))
    body.append(text(outliner, 952, 278, "高级档   level 1（缺省）", BODY, INK))
    body.append(lines(outliner, 952, 310, ["未见牌池按两家牌数采样成世界", "公开动作历史反向筛选世界", "每世界多步 playout，取平均价值最高"], TINY, MUTED, 24))
    body.append(text(outliner, 952, 412, "仍是启发式 playout，不是完整 UCT", TINY, RED))

    body.append(arrow(884, 336, 916, 336, SLATE))
    body.append(text(outliner, 848, 322, "仅出牌阶段", TINY, MUTED))

    body.append(rect(476, 470, 884, 130, CARD, LINE, rx=16))
    body.append(text(outliner, 508, 508, "回退路径", BODY, INK))
    body.append(lines(outliner, 508, 538, ["预算耗尽、未见牌数量不一致、或没有世界存活时，本次决策交给基础档评估，", "日志标记 fallback=1：它表示这次没有完成搜索，不等于两档等价。"], TINY, MUTED, 22))

    return frame(
        "AI 档位与决策路径",
        "两档 AI 都通过只读观测和带校验的牌局入口工作；基础档用启发式前瞻，高级档在未见牌采样出的世界上做多步 playout，失败时退回基础档。",
        body,
        footer(outliner, "档位在座位变成 AI 时锁定；运行中修改配置不会切换正在进行的手牌。"),
    )


def deployment(outliner: Outliner) -> str:
    """Image template, named volume and what lives where."""
    body = header(
        outliner,
        "DEPLOYMENT",
        "配置与地图放在命名卷，容器重建不丢失",
        "入口只补卷里缺失的文件；路径冲突或不可写时拒绝启动",
    )

    body.append(card(80, 232, 408, 214, GREEN))
    body.append(text(outliner, 112, 274, "镜像内只读模板", BODY, INK))
    body.append(rect(112, 292, 344, 38, GREEN_LIGHT, rx=8))
    body.append(text(outliner, 126, 317, "/opt/ddnet/server-data-template", TINY, GREEN))
    body.append(lines(outliner, 112, 360, ["autoexec_server.cfg　wordlist.txt", "maps/　maps7/　mapres/", "censorlist.txt　announcement.txt"], TINY, MUTED, 26))

    body.append(card(556, 232, 408, 214, SLATE))
    body.append(text(outliner, 588, 274, "命名卷", BODY, INK))
    body.append(rect(588, 292, 344, 38, SLATE_LIGHT, rx=8))
    body.append(text(outliner, 602, 317, "/opt/ddnet/data", TINY, SLATE))
    body.append(lines(outliner, 588, 360, ["配置与地图落盘，重建不丢", "牌局状态只在内存，重启清空", "已有文件永不覆盖"], TINY, MUTED, 26))

    body.append(arrow(492, 314, 552, 314, GREEN))

    body.append(card(1032, 232, 328, 214, RED))
    body.append(text(outliner, 1064, 274, "客户端材质", BODY, INK))
    body.append(lines(outliner, 1064, 306, ["由文档站托管：", "docs/public/skins/", "80 张牌面逐张下载"], TINY, MUTED, 26))
    body.append(text(outliner, 1064, 418, "不在镜像或服务端包内", TINY, RED))

    rules = (
        ("已有文件", "跳过，不比较内容", GREEN),
        ("缺失文件", "从模板补回，归 ddnet", GREEN),
        ("新版本新增项", "补入旧卷", GREEN),
        ("位置类型冲突", "报错并以非零状态退出", RED),
    )
    for index, (name, detail, colour) in enumerate(rules):
        x = 80 + index * 320
        body.append(rect(x, 480, 300, 72, CARD, LINE, rx=14))
        body.append(dot(x + 24, 516, 7, colour))
        body.append(text(outliner, x + 44, 510, name, TINY, INK))
        body.append(text(outliner, x + 44, 536, detail, TINY, MUTED))

    body.append(text(outliner, 80, 596, "入口以 root 补卷，随后 setpriv 降为 ddnet（uid 10001）运行；", TINY, MUTED))
    body.append(text(outliner, 80, 620, "HOME=/home/ddnet，运行时状态不写入卷。", TINY, MUTED))

    return frame(
        "容器数据卷与持久化",
        "镜像把服务端数据保存在只读模板里，命名卷挂到 /opt/ddnet/data；入口每次启动补缺失文件，已有文件不覆盖，路径异常时拒绝启动。",
        body,
        footer(outliner, "客户端材质由文档站分发；服务端包与镜像只携带服务端运行所需的数据。"),
    )


DIAGRAMS = {
    "overview": overview,
    "room-flow": room_flow,
    "projection": projection,
    "bot-decision": bot_decision,
    "deployment": deployment,
}


# --------------------------------------------------------------------------
# Output
# --------------------------------------------------------------------------


def audit_labels(name: str, outliner: Outliner) -> None:
    """Reject a label that leaves the page or runs into another label."""
    boxes: list[tuple[str, float, float, float, float]] = []
    for value, x, y, size in LABELS:
        ink = outliner.measure(value, size)
        if ink is None:
            continue
        left, top, right, bottom = x + ink[0], y + ink[1], x + ink[2], y + ink[3]
        if left < MARGIN or right > WIDTH - MARGIN or top < 0 or bottom > HEIGHT - 16:
            raise DiagramError(
                f"{name}: the label {value!r} leaves the page at "
                f"({left:.0f},{top:.0f})-({right:.0f},{bottom:.0f})"
            )
        boxes.append((value, left, top, right, bottom))
    for index, first in enumerate(boxes):
        for second in boxes[index + 1 :]:
            overlap_x = min(first[3], second[3]) - max(first[1], second[1])
            overlap_y = min(first[4], second[4]) - max(first[2], second[2])
            if overlap_x > 1 and overlap_y > 1:
                raise DiagramError(
                    f"{name}: the labels {first[0]!r} and {second[0]!r} overlap by "
                    f"{overlap_x:.0f}x{overlap_y:.0f} px"
                )


def build_svgs(outliner: Outliner) -> dict[str, str]:
    svgs: dict[str, str] = {}
    for name, builder in DIAGRAMS.items():
        LABELS.clear()
        svgs[name] = builder(outliner)
        audit_labels(name, outliner)
    return svgs


def write_svgs(svgs: dict[str, str], target: pathlib.Path) -> None:
    target.mkdir(parents=True, exist_ok=True)
    for name, svg in svgs.items():
        ET.fromstring(svg)  # Refuse to write malformed XML.
        (target / f"{name}.svg").write_text(svg, encoding="utf-8")


BROWSERS = (
    r"C:\Program Files\Google\Chrome\Application\chrome.exe",
    r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
    r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
)


def find_browser(explicit: str | None) -> str:
    if explicit:
        if not pathlib.Path(explicit).exists():
            raise DiagramError(f"the requested browser does not exist: {explicit}")
        return explicit
    for candidate in BROWSERS:
        if pathlib.Path(candidate).exists():
            return candidate
    for name in ("google-chrome", "chromium", "chromium-browser"):
        found = shutil.which(name)
        if found:
            return found
    raise DiagramError("no Chromium-based browser found; pass --browser PATH")


def export_png(browser: str, svg_paths: dict[str, pathlib.Path], target: pathlib.Path) -> None:
    """Screenshot each SVG at exactly WIDTH x HEIGHT into a PNG."""
    target.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ddz-art-") as workspace:
        workspace_path = pathlib.Path(workspace)
        profile = workspace_path / "profile"
        profile.mkdir()
        for name, svg_path in svg_paths.items():
            svg = svg_path.read_text(encoding="utf-8")
            page = (
                '<!doctype html><html><head><meta charset="utf-8">'
                f"<style>html,body{{margin:0;padding:0;width:{WIDTH}px;height:{HEIGHT}px;"
                f"overflow:hidden;background:{PAPER}}}svg{{display:block}}</style></head><body>"
                f"{svg}</body></html>"
            )
            html_path = workspace_path / f"{name}.html"
            html_path.write_text(page, encoding="utf-8")
            png_path = target / f"{name}.png"
            # `--no-sandbox` is required on the GitHub runner: it denies the
            # user namespaces Chromium's zygote needs and the browser exits with
            # `No usable sandbox!` before it renders anything. It is acceptable
            # here because the page is a locally generated SVG built by this
            # script, with no script, no external reference and no font file
            # (`test_no_script_font_or_embedded_image` and
            # `test_no_external_references` enforce that).
            command = [
                browser,
                "--headless=new",
                "--no-sandbox",
                "--disable-gpu",
                "--hide-scrollbars",
                "--no-first-run",
                "--disable-extensions",
                "--disable-background-networking",
                "--force-device-scale-factor=1",
                f"--window-size={WIDTH},{HEIGHT}",
                f"--user-data-dir={profile}",
                f"--screenshot={png_path}",
                html_path.as_uri(),
            ]
            result = subprocess.run(command, capture_output=True, text=True, check=False)
            if not png_path.is_file():
                raise DiagramError(
                    f"the browser produced no PNG for {name}: "
                    f"{result.stderr.strip() or result.stdout.strip()}"
                )
            check_png(png_path, WIDTH, HEIGHT)


def read_png(path: pathlib.Path) -> tuple[int, int, int, bytes]:
    """Decode an 8 bit RGB or RGBA PNG into raw samples.

    Only what this script writes is supported: no interlacing, no palette, no
    sixteen bit channels. That is enough to compare two renders of the same
    diagram and keeps the check free of image libraries.
    """
    payload = path.read_bytes()
    if not payload.startswith(b"\x89PNG\r\n\x1a\n"):
        raise DiagramError(f"{path} is not a PNG")
    position = 8
    header: tuple[int, int, int, int, int, int, int] | None = None
    idat = bytearray()
    while position < len(payload):
        (length,) = struct.unpack(">I", payload[position : position + 4])
        kind = payload[position + 4 : position + 8]
        body = payload[position + 8 : position + 8 + length]
        position += 12 + length
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    if header is None:
        raise DiagramError(f"{path} has no IHDR")
    width, height, depth, colour, compression, filtering, interlace = header
    if (depth, compression, filtering, interlace) != (8, 0, 0, 0) or colour not in (2, 6):
        raise DiagramError(f"{path} is not 8 bit non-interlaced RGB/RGBA")
    channels = 3 if colour == 2 else 4
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as error:
        raise DiagramError(f"{path} has unreadable pixel data: {error}") from error
    stride = width * channels
    expected = height * (stride + 1)
    if len(raw) != expected:
        raise DiagramError(f"{path} has {len(raw)} bytes of pixels, expected {expected}")
    pixels = bytearray(height * stride)
    previous = bytearray(stride)
    for row in range(height):
        base = row * (stride + 1)
        method = raw[base]
        source = raw[base + 1 : base + 1 + stride]
        current = bytearray(source)
        if method == 1:
            for index in range(channels, stride):
                current[index] = (current[index] + current[index - channels]) & 0xFF
        elif method == 2:
            for index in range(stride):
                current[index] = (current[index] + previous[index]) & 0xFF
        elif method == 3:
            for index in range(stride):
                left = current[index - channels] if index >= channels else 0
                current[index] = (current[index] + ((left + previous[index]) >> 1)) & 0xFF
        elif method == 4:
            for index in range(stride):
                left = current[index - channels] if index >= channels else 0
                upper = previous[index]
                upper_left = previous[index - channels] if index >= channels else 0
                estimate = left + upper - upper_left
                pa, pb, pc = abs(estimate - left), abs(estimate - upper), abs(estimate - upper_left)
                predictor = left if pa <= pb and pa <= pc else (upper if pb <= pc else upper_left)
                current[index] = (current[index] + predictor) & 0xFF
        elif method != 0:
            raise DiagramError(f"{path} uses filter {method}, which is invalid")
        pixels[row * stride : (row + 1) * stride] = current
        previous = current
    return width, height, channels, bytes(pixels)


def check_png(path: pathlib.Path, width: int, height: int) -> None:
    actual_width, actual_height, channels, _ = read_png(path)
    if (actual_width, actual_height) != (width, height):
        raise DiagramError(f"{path} is {actual_width}x{actual_height}, expected {width}x{height}")
    if channels not in (3, 4):
        raise DiagramError(f"{path} has {channels} channels")


def differing_share(left: pathlib.Path, right: pathlib.Path) -> float:
    """Share of pixels whose colour differs by more than PIXEL_DIFF_STEP."""
    aw, ah, ac, a = read_png(left)
    bw, bh, bc, b = read_png(right)
    if (aw, ah) != (bw, bh):
        return 1.0
    channels = min(ac, bc)
    total = aw * ah
    changed = 0
    for index in range(0, total * ac, ac):
        for channel in range(channels):
            if abs(a[index + channel] - b[index + channel]) > PIXEL_DIFF_STEP:
                changed += 1
                break
    return changed / total


def committed_problems(art_dir: pathlib.Path, image_dir: pathlib.Path) -> list[str]:
    """Structural problems of the committed figures, using the standard library only.

    This is what the documentation build runs. It cannot tell whether a figure is
    still what the generator would draw, because that needs the font outlines;
    `render-docs-art.yml` owns that question and reruns whenever `svg/` changes.
    What is checked here is that the files the site publishes exist, are the right
    size, decode, and still obey the rules the SVG tests assert (no script, no
    font, no external reference, no <text> instead of outlines).
    """
    problems: list[str] = []
    for name in DIAGRAMS:
        svg_file = art_dir / f"{name}.svg"
        if not svg_file.is_file():
            problems.append(f"{name}.svg: missing")
        else:
            try:
                root = ET.parse(svg_file).getroot()
            except ET.ParseError as error:
                problems.append(f"{name}.svg: unreadable XML: {error}")
            else:
                if root.get("width") != str(WIDTH) or root.get("height") != str(HEIGHT):
                    problems.append(f"{name}.svg: canvas is {root.get('width')}x{root.get('height')}")
                if root.get("viewBox") != f"0 0 {WIDTH} {HEIGHT}":
                    problems.append(f"{name}.svg: viewBox is {root.get('viewBox')!r}")
                for tag in ("title", "desc"):
                    element = root.find(f"{{http://www.w3.org/2000/svg}}{tag}")
                    if element is None or not (element.text or "").strip():
                        problems.append(f"{name}.svg: empty or missing <{tag}>")
                if root.find(".//{http://www.w3.org/2000/svg}text") is not None:
                    problems.append(f"{name}.svg: labels must be outlines, not <text>")
                payload = svg_file.read_text(encoding="utf-8")
                for needle in ("<script", "<image", "@font-face", "xlink:href"):
                    if needle in payload:
                        problems.append(f"{name}.svg: contains {needle}")
                for element in root.iter():
                    for attribute, value in element.attrib.items():
                        if attribute == "xmlns" or attribute == "{http://www.w3.org/2000/xmlns/}":
                            continue
                        if "http://" in value or "https://" in value:
                            problems.append(f"{name}.svg: external reference in {attribute}")

        png_file = image_dir / f"{name}.png"
        if not png_file.is_file():
            problems.append(f"{name}.png: missing")
            continue
        try:
            check_png(png_file, WIDTH, HEIGHT)
        except (DiagramError, OSError) as error:
            problems.append(f"{name}.png: {error}")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="rerender with a browser and compare the committed files")
    mode.add_argument(
        "--check-committed",
        action="store_true",
        help="validate the committed SVG and PNG without a browser or fontTools",
    )
    mode.add_argument(
        "--check-svg",
        action="store_true",
        help="compare the committed SVG with the generator; no render and no PNG check",
    )
    parser.add_argument("--browser", help="Chromium-based browser to render with")
    parser.add_argument("--art-dir", default=str(ART_DIR), help="where the SVG sources live")
    parser.add_argument("--image-dir", default=str(IMAGE_DIR), help="where the PNG files live")
    args = parser.parse_args()

    art_dir = pathlib.Path(args.art_dir)
    image_dir = pathlib.Path(args.image_dir)

    if args.check_committed:
        problems = committed_problems(art_dir, image_dir)
        if problems:
            print(f"art: {'; '.join(problems)}", file=sys.stderr)
            return 1
        print(f"art: {len(DIAGRAMS)} diagrams, committed SVG and PNG are well formed")
        return 0

    try:
        outliner = Outliner(FONT_PATH)
        svgs = build_svgs(outliner)

        if args.check_svg:
            # Cheap gate for `render-docs-art.yml`: a change to the package's own
            # README or licence must not install a browser. Only a source change
            # that alters an SVG earns the render.
            stale = [
                name
                for name, svg in svgs.items()
                if not (art_dir / f"{name}.svg").is_file()
                or (art_dir / f"{name}.svg").read_text(encoding="utf-8") != svg
            ]
            if stale:
                print(f"art: stale SVG sources: {', '.join(stale)}", file=sys.stderr)
                return 1
            print(f"art: {len(DIAGRAMS)} diagrams, committed SVG sources match the generator")
            return 0
        if not args.check:
            write_svgs(svgs, art_dir)
            export_png(
                find_browser(args.browser),
                {name: art_dir / f"{name}.svg" for name in DIAGRAMS},
                image_dir,
            )
            print(f"art: wrote {len(DIAGRAMS)} SVG to {art_dir} and {len(DIAGRAMS)} PNG to {image_dir}")
            return 0

        problems: list[str] = []
        for name, svg in svgs.items():
            committed = art_dir / f"{name}.svg"
            if not committed.is_file():
                problems.append(f"{name}.svg: missing")
            elif committed.read_text(encoding="utf-8") != svg:
                problems.append(f"{name}.svg: stale, run `python svg/render_docs_art.py` and commit the result")
            if not (image_dir / f"{name}.png").is_file():
                problems.append(f"{name}.png: missing")
        if problems:
            raise DiagramError("; ".join(problems))

        for name in DIAGRAMS:
            check_png(image_dir / f"{name}.png", WIDTH, HEIGHT)

        with tempfile.TemporaryDirectory(prefix="ddz-art-check-") as workspace:
            workspace_path = pathlib.Path(workspace)
            fresh_svg = workspace_path / "svg"
            write_svgs(svgs, fresh_svg)
            fresh_png = workspace_path / "png"
            export_png(
                find_browser(args.browser),
                {name: fresh_svg / f"{name}.svg" for name in DIAGRAMS},
                fresh_png,
            )
            for name in DIAGRAMS:
                share = differing_share(fresh_png / f"{name}.png", image_dir / f"{name}.png")
                if share > PIXEL_DIFF_LIMIT:
                    problems.append(f"{name}.png: {share:.2%} of pixels differ from a fresh render")
        if problems:
            raise DiagramError("; ".join(problems))

        print(f"art: {len(DIAGRAMS)} diagrams, SVG and PNG match the sources")
        return 0
    except DiagramError as error:
        print(f"art: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
