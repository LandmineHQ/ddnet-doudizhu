#!/usr/bin/env python3
"""Unit tests for tools/doudizhu/check_projection.py.

Every fixture in this file is SYNTHETIC: the CSV rows and log lines are written by the
tests themselves to exercise the checker's rules. They are not server output and prove
nothing about a real run. The point is the checker logic: if it cannot tell a valid
three region dump from a broken one, its verdict on a real run is worthless.

Run with:
    python tools/doudizhu/test_check_projection.py
    python -m unittest tools.doudizhu.test_check_projection
"""

from __future__ import annotations

import csv
import io
import math
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check_projection as cp  # noqa: E402

CSV_HEADER = [
    "tick", "role", "slot", "id", "seat", "relativeSeat", "cardIndex", "x", "y",
    "targetX", "targetY", "angle", "name", "skin", "weapon", "flags",
    "freezeStart", "freezeEnd", "jumpedTotal", "team", "score",
    "direction", "jumped", "emote", "attackTick",
    "verificationRound", "selectionCount", "seatRevealed",
]

# The header an older server wrote: the four pose columns were added together with
# the spectator projection. A checker that crashed on such a dump would refuse a
# run that is otherwise complete.
LEGACY_HEADER = CSV_HEADER[:21]

# A log that satisfies the controller and think gate checks. Synthetic.
BASE_LOG = """\
2026-01-01 I doudizhu: controller initialized; seat_count=3
2026-01-01 I doudizhu: resource room enter; client_id=0
2026-01-01 I doudizhu: resource load done; client_id=0
2026-01-01 I doudizhu: verification enter; client_id=0 flow=4 region=verification
2026-01-01 I doudizhu: verification accepted; client_id=0 round=1
2026-01-01 I doudizhu: lobby entry confirmed; client_id=0
2026-01-01 I doudizhu: flow change; client_id=0 flow=1 region=lobby
2026-01-01 I doudizhu: seat assigned; client_id=0 seat=0
2026-01-01 I doudizhu: bot action; seat=1 state=PLAYING think_ticks=50
2026-01-01 I doudizhu: bot action; seat=2 state=PLAYING think_ticks=50
"""


def row(**fields: object) -> dict[str, str]:
    """Build one CSV row with neutral defaults, overridden by keyword."""
    base = {key: "0" for key in CSV_HEADER}
    base.update({"role": "button", "name": "", "skin": "ddz1_button", "weapon": "-1", "team": "2"})
    base.update({key: str(value) for key, value in fields.items()})
    return base


def write_dump(directory: str, base: str, rows: list[dict[str, str]]) -> None:
    path = os.path.join(directory, base + ".csv")
    with open(path, "w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=CSV_HEADER)
        writer.writeheader()
        for entry in rows:
            writer.writerow(entry)


def resource_rows(full: bool, language: str = "en") -> list[dict[str, str]]:
    """Resource room rows: the LOAD button, the three caption lines and the grid.

    The hint lines are captions of the button, so they share its row and their
    name plates sit directly above it; the button is still the only hit target.
    The language picks the exact text, like the controller does per viewer.
    """
    ox, oy = cp.REGION_ORIGIN["resource"]
    hints = ("F1: see PM", "Follow PM", "F1: skin URL") if language == "en" else ("按F1看私聊", "按私聊操作", "F1设皮肤URL")
    load_skin = "ddz1_button_load" if language == "en" else "ddz1_button_zh_load"
    rows = [row(role="button", slot=5, id=10, cardIndex=1, x=ox, y=oy + cp.BUTTON_Y, skin=load_skin)]
    for index, text in enumerate(hints):
        rows.append(
            row(
                role="hint",
                slot=40 + index,
                id=40 + index,
                cardIndex=index + 1,
                x=ox + (index - 1) * cp.RESOURCE_HINT_STEP_X,
                y=oy + cp.RESOURCE_HINT_Y,
                name=text,
                skin=cp.TRANSPARENT_SKIN,
            )
        )
    if not full:
        return rows
    manifest = cp.resource_manifest_for_language(language)
    for index, skin in enumerate(manifest):
        grid_row, col = divmod(index, cp.RESOURCE_COLUMNS)
        rows.append(
            row(
                role="resource-skin",
                slot=index,
                id=100 + index,
                cardIndex=index,
                x=cp.REGION_ORIGIN["resource"][0] + cp.RESOURCE_FIRST_X + cp.RESOURCE_STEP_X * col,
                y=cp.REGION_ORIGIN["resource"][1] + cp.RESOURCE_FIRST_Y + cp.RESOURCE_STEP_Y * grid_row,
                skin=skin,
            )
        )
    return rows


def language_rows() -> list[dict[str, str]]:
    """Entry language selection room: left China ball (中文), right USA ball (English)."""
    ox, oy = cp.REGION_ORIGIN["language"]
    rows: list[dict[str, str]] = []
    for index, (name, skin) in enumerate(cp.LANGUAGE_OPTIONS):
        offset_x = -cp.LANGUAGE_OPTION_X if index == 0 else cp.LANGUAGE_OPTION_X
        rows.append(
            row(
                role=cp.ROLE_LANGUAGE_OPTION,
                slot=66 + index,
                id=110 + index,
                cardIndex=index,
                x=ox + offset_x,
                y=oy + cp.LANGUAGE_OPTION_Y,
                name=name,
                skin=skin,
            )
        )
    return rows


def lobby_rows() -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["lobby"]
    return [
        row(role="lobby-avatar", id=20, seat=0, relativeSeat=0, x=ox - 150, y=oy - 205, name="A", skin="default"),
        row(role="lobby-avatar", id=21, seat=1, relativeSeat=1, x=ox + 150, y=oy - 205, name="AI B", skin="default"),
        row(role="lobby-avatar", id=22, seat=2, relativeSeat=2, x=ox, y=oy - 250, name="", skin="default"),
        row(role="button", slot=6, id=23, cardIndex=1, x=ox, y=oy + 90, skin="ddz1_button_join"),
        row(role="button", slot=7, id=24, cardIndex=2, x=ox + 96, y=oy + 90, skin="ddz1_button_spectate"),
    ]


def verification_rows(round_index: int = 1, selection: int = 0, candidates: list[str] | None = None,
                     code: list[str] | None = None) -> list[dict[str, str]]:
    """Code room rows: three prompt sections, a status line, four code cards, eight
    candidates and one CONFIRM button. Synthetic, laid out with the same constants
    the checker and the server use."""
    ox, oy = cp.REGION_ORIGIN["verification"]
    if candidates is None:
        candidates = ["ddz1_3s", "ddz1_5h", "ddz1_8c", "ddz1_jd", "ddz1_qs", "ddz1_kh", "ddz1_2c", "ddz1_9d"]
    if code is None:
        # A subsequence of the candidates, in an order of its own.
        code = [candidates[0], candidates[4], candidates[2], candidates[6]]
    extra = {"verificationRound": str(round_index), "selectionCount": str(selection)}
    rows: list[dict[str, str]] = []
    prompts = ["请按顺序", "点击以下", "卡牌"]
    # Slots mirror CVisualId: the prompt is the hint slot, the two status lines borrow
    # the seat label slots, the status uses the table leave slot, the code cards borrow
    # the played card slots and CONFIRM takes button slot 1.
    prompt_slots = [44, 48, 49]
    for index, text in enumerate(prompts):
        rows.append(
            row(
                role="hint",
                slot=prompt_slots[index],
                id=prompt_slots[index],
                cardIndex=index + 1,
                x=ox - 120.0 + 120.0 * index,
                y=oy - 230,
                name=text,
                skin=cp.TRANSPARENT_SKIN,
                **extra,
            )
        )
    rows.append(
        row(
            role="hint",
            slot=50,
            id=50,
            cardIndex=4,
            x=ox + 250,
            y=oy + 250,
            name="依次选择",
            skin=cp.TRANSPARENT_SKIN,
            **extra,
        )
    )
    for index, skin in enumerate(code):
        rows.append(
            row(
                role="code-card",
                slot=20 + index,
                id=20 + index,
                cardIndex=index,
                x=ox - cp.VERIFICATION_CODE_STEP_X * 1.5 + cp.VERIFICATION_CODE_STEP_X * index,
                y=oy + cp.VERIFICATION_CODE_Y,
                skin=skin,
                **extra,
            )
        )
    for index, skin in enumerate(candidates):
        rows.append(
            row(
                role="card-face",
                slot=index,
                id=index,
                cardIndex=index,
                x=ox + cp.VERIFICATION_FIRST_X + cp.VERIFICATION_STEP_X * (index % cp.VERIFICATION_COLUMNS),
                y=oy + cp.VERIFICATION_CANDIDATE_Y[index // cp.VERIFICATION_COLUMNS],
                skin=skin,
                **extra,
            )
        )
    rows.append(
        row(
            role="button",
            slot=41,
            id=41,
            cardIndex=1,
            x=ox + cp.VERIFICATION_CONFIRM[0],
            y=oy + cp.VERIFICATION_CONFIRM[1],
            skin="ddz1_button_confirm",
            **extra,
        )
    )
    return rows


def table_rows(seat: int) -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["table"]
    right_seat = (seat + 1) % 3
    left_seat = (seat + 2) % 3
    return [
        row(role="avatar", id=30, seat=seat, relativeSeat=0, x=ox, y=oy, name="A", skin="default"),
        row(
            role="avatar",
            id=31,
            seat=right_seat,
            relativeSeat=1,
            x=ox + cp.OTHER_RIGHT_X,
            y=oy + cp.OTHER_Y,
            name="AI B",
            skin="default",
        ),
        row(
            role="avatar",
            id=32,
            seat=left_seat,
            relativeSeat=2,
            x=ox + cp.OTHER_LEFT_X,
            y=oy + cp.OTHER_Y,
            name="AI C",
            skin="default",
        ),
        # Identity plates: a transparent body, only the name plate is visible. One
        # seat is the landlord, the other two are farmers, and the viewer's own
        # plate sits in the lower left corner because relative seat 0 is the anchor.
        row(
            role="seat-label",
            id=33,
            seat=right_seat,
            relativeSeat=1,
            x=ox + cp.OTHER_RIGHT_X + cp.SEAT_LABEL_OFFSET_X,
            y=oy + cp.OTHER_Y,
            name="LANDLORD",
            skin="ddz1_transparent",
        ),
        row(
            role="seat-label",
            id=34,
            seat=left_seat,
            relativeSeat=2,
            x=ox + cp.OTHER_LEFT_X - cp.SEAT_LABEL_OFFSET_X,
            y=oy + cp.OTHER_Y,
            name="FARMER",
            skin="ddz1_transparent",
        ),
        row(
            role="seat-label",
            id=35,
            seat=seat,
            relativeSeat=0,
            x=ox + cp.SELF_SEAT_LABEL_X,
            y=oy + cp.SELF_SEAT_LABEL_Y,
            name="FARMER",
            skin="ddz1_transparent",
        ),
        row(role="card-face", id=40, seat=seat, cardIndex=0, x=ox, y=oy + 200, skin="ddz1_3s"),
        row(
            role="card-back",
            id=41,
            seat=right_seat,
            cardIndex=0,
            x=ox + cp.OTHER_RIGHT_X,
            y=oy + cp.OTHER_Y + cp.OPPONENT_FIRST_ROW_Y,
            skin="ddz1_back",
        ),
        row(role="played-card", id=42, seat=seat, cardIndex=0, x=ox, y=oy - 100, skin="ddz1_ks"),
        row(role="hint", id=43, slot=9, x=ox + 300, y=oy + 90, name="SPACE / CLICK", skin="default"),
        row(role="button", id=44, slot=1, cardIndex=0, x=ox, y=oy + 90, skin="ddz1_button_play"),
        # The table's own LEAVE sits away from the four phase slots.
        row(
            role="button",
            id=45,
            slot=25,
            cardIndex=0,
            seat=-1,
            x=ox + cp.TABLE_LEAVE_X,
            y=oy + cp.TABLE_LEAVE_Y,
            skin="ddz1_button_leave",
        ),
        # Optional Auto/Resume delegate button above LEAVE in the same column.
        row(
            role="button",
            id=29,
            slot=26,
            cardIndex=0,
            seat=-1,
            x=ox + cp.DELEGATE_BUTTON_X,
            y=oy + cp.DELEGATE_BUTTON_Y,
            skin="ddz1_button_auto",
        ),
    ]


def spectator_rows() -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["table"]
    return [
        row(role="card-back", id=50, seat=0, cardIndex=0, x=ox, y=oy + 200, skin="ddz1_back"),
        row(role="played-card", id=51, seat=1, cardIndex=0, x=ox, y=oy - 100, skin="ddz1_qh"),
        # The spectator LEAVE shares the table's own lower right corner so it can
        # never sit on the centre seat's card backs.
        row(
            role="button",
            id=52,
            slot=1,
            cardIndex=0,
            seat=-1,
            x=ox + cp.SPECTATOR_LEAVE_X,
            y=oy + cp.SPECTATOR_LEAVE_Y,
            skin="ddz1_button_leave",
        ),
    ]


def watcher_gaze(slot: int, viewer_seat: int, seat: int) -> tuple[float, float]:
    """Quantized gaze of a watcher drawn at `slot` looking at authoritative `seat`.

    Mirrors `doudizhu::SpectatorLookDirection` together with the dump's
    `round_to_int(vector * 100)`: the direction leaves the watcher's own arc slot and
    lands on the seat as this viewer sees it. Computing the expected value here, from
    the same geometry the server uses, keeps the fixtures independent of any single
    hardcoded coordinate.
    """
    relative = seat if viewer_seat < 0 else (seat - viewer_seat) % 3
    from_x, from_y = cp.spectator_offset(slot)
    to_x, to_y = cp.SEAT_OFFSET[relative]
    dx, dy = to_x - from_x, to_y - from_y
    length = math.hypot(dx, dy)
    return round(dx / length * 100), round(dy / length * 100)


def watcher_row(
    index: int,
    name: str | None = None,
    skin: str | None = None,
    tick: int = 0,
    viewer_seat: int = -1,
    look_seat: int = -1,
) -> dict[str, str]:
    """One real watcher avatar at its side position, neutral pose."""
    ox, oy = cp.REGION_ORIGIN["table"]
    offset_x, offset_y = cp.spectator_offset(index)
    target_x, target_y = (0, 100) if look_seat < 0 else watcher_gaze(index, viewer_seat, look_seat)
    return row(
        tick=tick,
        role="spectator-avatar",
        id=60 + index,
        seat=-1,
        relativeSeat=-1,
        cardIndex=index,
        x=ox + offset_x,
        y=oy + offset_y,
        targetX=target_x,
        targetY=target_y,
        name=name if name is not None else f"watcher{index}",
        skin=skin if skin is not None else f"skin{index}",
        weapon=-1,
        score=index + 1,
        direction=0,
        jumped=0,
        emote=cp.NEUTRAL_EYE_EMOTE,
        attackTick=0,
    )


def overflow_row(tick: int = 0) -> dict[str, str]:
    """The sixth slot: an unnamed-on-the-wire indicator standing for nobody."""
    ox, oy = cp.REGION_ORIGIN["table"]
    offset_x, offset_y = cp.spectator_offset(cp.SPECTATOR_OVERFLOW)
    return row(
        tick=tick,
        role="spectator-avatar",
        id=59,
        seat=-1,
        relativeSeat=-1,
        cardIndex=cp.SPECTATOR_OVERFLOW,
        x=ox + offset_x,
        y=oy + offset_y,
        targetX=0,
        targetY=100,
        name=cp.SPECTATOR_OVERFLOW_TEXT[0],
        skin="default",
        weapon=-1,
        score=cp.SPECTATOR_OVERFLOW + 1,
        direction=0,
        jumped=0,
        emote=cp.NEUTRAL_EYE_EMOTE,
        attackTick=0,
    )


def spectator_dump(
    count: int,
    overflow: bool = False,
    tick: int = 0,
    viewer_seat: int = -1,
    look_seats: dict[int, int] | None = None,
) -> list[dict[str, str]]:
    """A full spectator snapshot: the base objects plus `count` watchers."""
    rows = spectator_rows()
    seats = look_seats or {}
    for index in range(count):
        rows.append(watcher_row(index, tick=tick, viewer_seat=viewer_seat, look_seat=seats.get(index, -1)))
    if overflow:
        rows.append(overflow_row(tick=tick))
    return rows


def seated_dump(
    seat: int,
    count: int = 5,
    overflow: bool = True,
    tick: int = 0,
    look_seats: dict[int, int] | None = None,
) -> list[dict[str, str]]:
    """A seated table snapshot carrying the same watcher row the spectator sees."""
    rows = table_rows(seat)
    for entry in rows:
        entry["tick"] = str(tick)
    seats = look_seats or {}
    for index in range(count):
        rows.append(watcher_row(index, tick=tick, viewer_seat=seat, look_seat=seats.get(index, -1)))
    if overflow:
        rows.append(overflow_row(tick=tick))
    return rows


def write_legacy_dump(directory: str, base: str, rows: list[dict[str, str]]) -> None:
    """Write a dump with the pre spectator header, i.e. without the pose columns."""
    path = os.path.join(directory, base + ".csv")
    with open(path, "w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=LEGACY_HEADER, extrasaction="ignore")
        writer.writeheader()
        for entry in rows:
            writer.writerow(entry)


class CheckerTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = self._tmp.name
        self.log = os.path.join(self.dir, "server.log")
        with open(self.log, "w", encoding="utf-8") as handle:
            handle.write(BASE_LOG)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def checker(self) -> cp.Checker:
        return cp.Checker(self.dir, self.log)

    # ---- manifest ---------------------------------------------------------
    def test_manifest_has_109_unique_entries(self) -> None:
        manifest = cp.resource_manifest()
        self.assertEqual(len(manifest), 109)
        self.assertEqual(len(set(manifest)), 109)
        self.assertEqual(manifest[0], "ddz1_3s")
        self.assertEqual(manifest[51], "ddz1_2d")
        self.assertEqual(manifest[52:59], ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_transparent", "ddz1_button", "ddz1_item_egg", "ddz1_item_tomato"])
        self.assertEqual(manifest[59], "ddz1_button_ready")
        self.assertEqual(manifest[83], "ddz1_button_resume")
        self.assertEqual(manifest[84], "ddz1_button_zh_ready")
        self.assertEqual(manifest[-3:], ["ddz1_button_zh_hint", "ddz1_button_zh_auto", "ddz1_button_zh_resume"])

    def test_manifest_for_language_keeps_84_entries_of_one_language(self) -> None:
        english = cp.resource_manifest_for_language("en")
        chinese = cp.resource_manifest_for_language("zh")
        self.assertEqual(len(english), 84)
        self.assertEqual(len(chinese), 84)
        self.assertEqual(english[:59], cp.resource_manifest()[:59])
        self.assertEqual(chinese[:59], cp.resource_manifest()[:59])
        self.assertTrue(all(not skin.startswith("ddz1_button_zh_") for skin in english[59:]))
        self.assertTrue(all(skin.startswith("ddz1_button_zh_") for skin in chinese[59:]))
        self.assertEqual(english[59], "ddz1_button_ready")
        self.assertEqual(chinese[59], "ddz1_button_zh_ready")
        self.assertEqual(english[-1], "ddz1_button_resume")
        self.assertEqual(chinese[-1], "ddz1_button_zh_resume")

    # ---- language room ----------------------------------------------------
    def test_language_room_passes(self) -> None:
        write_dump(self.dir, "projection-language-client0", language_rows())
        checker = self.checker()
        checker.check_language(0)
        self.assertEqual(checker.failures, [])

    def test_language_room_wrong_position_fails(self) -> None:
        rows = language_rows()
        rows[0]["x"] = str(float(rows[0]["x"]) + 20.0)
        write_dump(self.dir, "projection-language-client0", rows)
        checker = self.checker()
        checker.check_language(0)
        self.assertTrue(any("language option 0 at" in message for message in checker.failures))

    def test_language_room_wrong_skin_fails(self) -> None:
        rows = language_rows()
        rows[0]["skin"] = "united_states"
        write_dump(self.dir, "projection-language-client0", rows)
        checker = self.checker()
        checker.check_language(0)
        self.assertTrue(any("skin" in message for message in checker.failures))

    def test_language_room_wrong_name_fails(self) -> None:
        rows = language_rows()
        rows[1]["name"] = "Chinese"
        write_dump(self.dir, "projection-language-client0", rows)
        checker = self.checker()
        checker.check_language(0)
        self.assertTrue(any("name" in message for message in checker.failures))

    def test_language_room_missing_option_fails(self) -> None:
        write_dump(self.dir, "projection-language-client0", language_rows()[:1])
        checker = self.checker()
        checker.check_language(0)
        self.assertTrue(any("language options" in message for message in checker.failures))

    def test_language_room_foreign_role_fails(self) -> None:
        rows = language_rows()
        rows.append(row(role="button", slot=1, id=99, x=0, y=0, skin="ddz1_button_load"))
        write_dump(self.dir, "projection-language-client0", rows)
        checker = self.checker()
        checker.check_language(0)
        self.assertTrue(any("foreign object" in message for message in checker.failures))

    # ---- resource room ----------------------------------------------------
    def test_resource_full_grid_passes(self) -> None:
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=True))
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])

    def test_resource_wrong_skin_order_fails(self) -> None:
        rows = resource_rows(full=True)
        skins = [entry for entry in rows if entry["role"] == "resource-skin"]
        skins[3]["skin"] = skins[4]["skin"]
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("expected" in message for message in checker.failures))

    def test_resource_partial_grid_is_a_note_not_a_failure(self) -> None:
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=False))
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("no resource skins yet" in note for note in checker.notes))

    def test_resource_missing_load_button_is_allowed(self) -> None:
        # The controller withdraws LOAD once the reveal starts, so a dump taken during
        # LOADING or after READY has no button. The full grid plus no button is the
        # post-press state and must pass with a note.
        rows = [entry for entry in resource_rows(full=True) if entry["role"] != "button"]
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("offers nothing to press" in note for note in checker.notes))

    def test_resource_ready_offers_verify(self) -> None:
        # Once the list has settled the room offers VERIFY instead of LOAD: the
        # reveal never moves the client by itself, and the lobby is entered only
        # through the code room, so a plain JOIN must not appear here at all.
        ox, oy = cp.REGION_ORIGIN["resource"]
        rows = [entry for entry in resource_rows(full=True) if entry["role"] != "button"]
        rows.append(row(role="button", slot=5, id=10, cardIndex=1, x=ox, y=oy + 90, skin="ddz1_button_verify"))
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("VERIFY is offered" in note for note in checker.notes))

    def test_resource_join_button_is_a_foreign_button(self) -> None:
        # The room no longer has a JOIN: a dump that still shows one means the old
        # confirm path is reachable, which is exactly the regression this stage
        # exists to catch.
        ox, oy = cp.REGION_ORIGIN["resource"]
        rows = [entry for entry in resource_rows(full=True) if entry["role"] != "button"]
        rows.append(row(role="button", slot=5, id=10, cardIndex=1, x=ox, y=oy + 90, skin="ddz1_button_join"))
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("foreign button" in message for message in checker.failures))

    def test_resource_foreign_button_fails(self) -> None:
        ox, oy = cp.REGION_ORIGIN["resource"]
        rows = resource_rows(full=True)
        rows.append(row(role="button", slot=6, id=11, cardIndex=1, x=ox, y=oy + 90, skin="ddz1_button_spectate"))
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("foreign button" in message for message in checker.failures))

    def test_resource_named_button_fails(self) -> None:
        rows = resource_rows(full=True)
        rows[0]["name"] = "LOAD"
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("hide names" in message for message in checker.failures))

    def test_resource_hints_share_the_button_row(self) -> None:
        # The caption lines are drawn on the button's row, so their bodies and the
        # name plates above them read as one block instead of covering the grid.
        # They sit at -260, 0 and +260: a tee-sized pitch would overlap the text.
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=True))
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])
        ox, oy = cp.REGION_ORIGIN["resource"]
        self.assertGreaterEqual(cp.RESOURCE_HINT_STEP_X, 240.0)
        hints = [entry for entry in resource_rows(full=True) if entry["role"] == "hint"]
        self.assertEqual(len(hints), cp.RESOURCE_HINT_COUNT)
        for index, entry in enumerate(hints):
            self.assertEqual(float(entry["x"]), ox + (index - 1) * cp.RESOURCE_HINT_STEP_X)
            self.assertEqual(float(entry["y"]), oy + cp.BUTTON_Y)
        self.assertEqual(cp.RESOURCE_HINT_Y, cp.BUTTON_Y)

    def test_resource_hint_above_the_button_fails(self) -> None:
        rows = resource_rows(full=True)
        for entry in rows:
            if entry["role"] == "hint":
                entry["y"] = str(float(entry["y"]) - 76.0)
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("hint at y=" in message for message in checker.failures))

    def test_resource_hints_pass_in_either_language(self) -> None:
        # The three lines are written by the mod, so a Chinese viewer reads the
        # Chinese form in the same three slots and at the same row.
        ox, oy = cp.REGION_ORIGIN["resource"]
        for language in ("en", "zh"):
            rows = resource_rows(full=True, language=language)
            write_dump(self.dir, "projection-resource-client0", rows)
            checker = self.checker()
            checker.check_resource(0)
            self.assertEqual(checker.failures, [], f"language {language}")
            hints = [entry for entry in rows if entry["role"] == "hint"]
            self.assertTrue(any("F1" in entry["name"] for entry in hints), f"language {language}")
            for index, entry in enumerate(hints):
                self.assertLessEqual(len(entry["name"].encode("utf-8")), cp.MAX_NAME_BYTES)
                self.assertEqual(float(entry["x"]), ox + (index - 1) * cp.RESOURCE_HINT_STEP_X, f"language {language}")
                self.assertEqual(float(entry["y"]), oy + cp.BUTTON_Y, f"language {language}")

    def test_resource_other_language_skin_fails(self) -> None:
        # A Chinese viewer loads only its own 80-entry list; an English button in
        # the grid means the other language's skins were loaded or projected.
        rows = resource_rows(full=True, language="zh")
        skins = [entry for entry in rows if entry["role"] == "resource-skin"]
        skins[57]["skin"] = "ddz1_button_ready"
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("expected" in message or "other language" in message for message in checker.failures))

    def test_resource_103_skins_fails(self) -> None:
        # The old 103-entry grid must be rejected: each viewer only sees 80.
        rows = resource_rows(full=True, language="en")
        manifest = cp.resource_manifest()
        skins = [entry for entry in rows if entry["role"] == "resource-skin"]
        for index, skin in enumerate(manifest):
            if index >= len(skins):
                grid_row, col = divmod(index, cp.RESOURCE_COLUMNS)
                rows.append(
                    row(
                        role="resource-skin",
                        slot=index,
                        id=100 + index,
                        cardIndex=index,
                        x=cp.REGION_ORIGIN["resource"][0] + cp.RESOURCE_FIRST_X + cp.RESOURCE_STEP_X * col,
                        y=cp.REGION_ORIGIN["resource"][1] + cp.RESOURCE_FIRST_Y + cp.RESOURCE_STEP_Y * grid_row,
                        skin=skin,
                    )
                )
            else:
                skins[index]["skin"] = skin
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("resource skins" in message or "other language" in message for message in checker.failures))

    def test_resource_hint_too_close_fails(self) -> None:
        # A tee-sized pitch is the regression the wider constant exists for: the
        # invisible bodies separate, the caption text still overlaps.
        rows = resource_rows(full=True)
        ox, oy = cp.REGION_ORIGIN["resource"]
        for entry in rows:
            if entry["role"] == "hint" and int(entry["cardIndex"]) == 2:
                entry["x"] = str(ox + 220.0)
                break
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("hint" in message and "at x=" in message for message in checker.failures))

    def test_resource_hint_too_long_fails(self) -> None:
        rows = resource_rows(full=True, language="zh")
        for entry in rows:
            if entry["role"] == "hint":
                entry["name"] = "按F1查看私聊并设置皮肤地址"
                break
        write_dump(self.dir, "projection-resource-client0", rows)
        checker = self.checker()
        checker.check_resource(0)
        self.assertTrue(any("the name field holds" in message for message in checker.failures))

    # ---- verification room ------------------------------------------------
    def test_verification_passes(self) -> None:
        write_dump(self.dir, "projection-verification-client0", verification_rows())
        checker = self.checker()
        checker.check_verification(0)
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("no code room input snapshots" in note for note in checker.notes))

    def test_verification_selected_candidate_is_lifted(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["role"] == cp.ROLE_CARD_FACE and entry["cardIndex"] == "2":
                entry["y"] = str(float(entry["y"]) - cp.VERIFICATION_SELECTED_LIFT)
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertEqual(checker.failures, [])

    def test_verification_wrong_candidate_height_fails(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["role"] == cp.ROLE_CARD_FACE and entry["cardIndex"] == "0":
                entry["y"] = str(float(entry["y"]) - 40)
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("candidate 0 y=" in message for message in checker.failures))

    def test_verification_missing_candidate_fails(self) -> None:
        rows = [entry for entry in verification_rows() if not (entry["role"] == cp.ROLE_CARD_FACE and entry["cardIndex"] == "7")]
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("7 candidates" in message for message in checker.failures))

    def test_verification_repeated_candidate_fails(self) -> None:
        rows = verification_rows()
        faces = [entry for entry in rows if entry["role"] == cp.ROLE_CARD_FACE]
        faces[1]["skin"] = faces[0]["skin"]
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("candidate row repeats" in message for message in checker.failures))

    def test_verification_code_outside_the_candidates_fails(self) -> None:
        rows = verification_rows()
        codes = [entry for entry in rows if entry["role"] == cp.ROLE_CODE_CARD]
        codes[0]["skin"] = "ddz1_ks"
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("is not among the eight candidates" in message for message in checker.failures))

    def test_verification_repeated_code_card_fails(self) -> None:
        rows = verification_rows()
        codes = [entry for entry in rows if entry["role"] == cp.ROLE_CODE_CARD]
        codes[3]["skin"] = codes[0]["skin"]
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("code repeats a card" in message for message in checker.failures))

    def test_verification_wrong_code_row_fails(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["role"] == cp.ROLE_CODE_CARD and entry["cardIndex"] == "2":
                entry["x"] = str(float(entry["x"]) + 30)
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("code card 2 x=" in message for message in checker.failures))

    def test_verification_wrong_confirm_position_fails(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["skin"] == "ddz1_button_confirm":
                entry["y"] = str(float(entry["y"]) - 60)
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("CONFIRM at" in message for message in checker.failures))

    def test_verification_foreign_button_fails(self) -> None:
        rows = verification_rows()
        rows.append(row(role="button", slot=9, id=90, cardIndex=2, x=0, y=0, skin="ddz1_button_join"))
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("foreign button" in message for message in checker.failures))

    def test_verification_missing_instruction_fails(self) -> None:
        rows = [entry for entry in verification_rows() if not (entry["role"] == cp.ROLE_HINT and entry["cardIndex"] == "3")]
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("3 instruction labels" in message for message in checker.failures))

    def test_verification_instruction_too_long_fails(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["role"] == cp.ROLE_HINT and entry["cardIndex"] == "1":
                entry["name"] = "请按顺序点击以下卡牌"
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("the name field holds" in message for message in checker.failures))

    def test_verification_named_card_fails(self) -> None:
        rows = verification_rows()
        for entry in rows:
            if entry["role"] == cp.ROLE_CODE_CARD:
                entry["name"] = "3S"
                break
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("hide names" in message for message in checker.failures))

    def test_verification_foreign_role_fails(self) -> None:
        rows = verification_rows()
        rows.append(row(role="avatar", slot=60, id=91, seat=0, relativeSeat=0, x=0, y=0, name="A", skin="default"))
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("foreign object" in message for message in checker.failures))

    def test_verification_duplicate_slot_fails(self) -> None:
        rows = verification_rows()
        rows.append(row(role="button", slot="0", id=92, cardIndex=1, x=0, y=300, skin="ddz1_button_confirm"))
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("share one slot" in message or "CONFIRM buttons" in message for message in checker.failures))

    def test_verification_history_proves_the_refresh(self) -> None:
        write_dump(self.dir, "projection-verification-client0", verification_rows(round_index=2))
        write_dump(self.dir, "projection-verification-client0-t100-step1", verification_rows(round_index=1, selection=4))
        write_dump(self.dir, "projection-verification-client0-t200-step1", verification_rows(round_index=2))
        checker = self.checker()
        checker.check_verification(0)
        self.assertEqual(checker.failures, [])

    def test_verification_history_refresh_keeping_the_selection_fails(self) -> None:
        write_dump(self.dir, "projection-verification-client0", verification_rows(round_index=2))
        write_dump(self.dir, "projection-verification-client0-t100-step1", verification_rows(round_index=1, selection=4))
        write_dump(self.dir, "projection-verification-client0-t200-step1", verification_rows(round_index=2, selection=2))
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("still selected" in message for message in checker.failures))

    def test_verification_history_without_a_consecutive_round_fails(self) -> None:
        write_dump(self.dir, "projection-verification-client0", verification_rows(round_index=3))
        write_dump(self.dir, "projection-verification-client0-t100-step1", verification_rows(round_index=1, selection=4))
        write_dump(self.dir, "projection-verification-client0-t200-step1", verification_rows(round_index=3))
        checker = self.checker()
        checker.check_verification(0)
        self.assertTrue(any("without a consecutive step" in message for message in checker.failures))

    # ---- lobby ------------------------------------------------------------
    def test_lobby_passes(self) -> None:
        write_dump(self.dir, "projection-lobby-client0", lobby_rows())
        checker = self.checker()
        checker.check_lobby(0)
        self.assertEqual(checker.failures, [])

    def test_lobby_empty_seat_without_name_is_allowed(self) -> None:
        # An unoccupied chair keeps a neutral skin and no name, so an empty name on a
        # lobby avatar is legal. The dump carries no separate "occupied" flag, so a
        # single empty name cannot be told apart from an empty chair.
        rows = lobby_rows()
        self.assertEqual(rows[2]["name"], "")
        write_dump(self.dir, "projection-lobby-client0", rows)
        checker = self.checker()
        checker.check_lobby(0)
        self.assertEqual(checker.failures, [])

    def test_table_all_persons_nameless_fails(self) -> None:
        # Every name carrying object without a name is not an empty chair: the whole
        # name layer would be missing, so this direction is asserted. The identity
        # plates count as persons for this rule, so they are cleared too.
        rows = table_rows(0)
        for entry in rows:
            if entry["role"] in ("avatar", "lobby-avatar", "chat-head", "seat-label"):
                entry["name"] = ""
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("names are missing entirely" in message for message in checker.failures))

    def test_table_one_named_person_passes(self) -> None:
        # Empty seats are legal, so one named person among the avatars is enough.
        rows = table_rows(0)
        for entry in rows:
            if entry["role"] == "avatar":
                entry["name"] = ""
        next(entry for entry in rows if entry["role"] == "avatar")["name"] = "A"
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [])

    def test_lobby_missing_spectate_fails(self) -> None:
        rows = [entry for entry in lobby_rows() if entry["skin"] != "ddz1_button_spectate"]
        write_dump(self.dir, "projection-lobby-client0", rows)
        checker = self.checker()
        checker.check_lobby(0)
        self.assertTrue(any("SPECTATE" in message for message in checker.failures))

    def test_lobby_wrong_avatar_count_fails(self) -> None:
        rows = [entry for entry in lobby_rows() if entry["role"] != "lobby-avatar"]
        rows += lobby_rows()[:2]
        write_dump(self.dir, "projection-lobby-client0", rows)
        checker = self.checker()
        checker.check_lobby(0)
        self.assertTrue(any("lobby avatars" in message for message in checker.failures))

    # ---- spectator --------------------------------------------------------
    def test_spectator_passes(self) -> None:
        write_dump(self.dir, "projection-spectator-client1", spectator_rows())
        checker = self.checker()
        checker.check_spectator(1)
        self.assertEqual(checker.failures, [])

    def test_spectator_card_face_fails(self) -> None:
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = spectator_rows()
        rows.append(row(role="card-face", id=60, seat=0, x=ox, y=oy + 200, skin="ddz1_3s"))
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("did not reveal" in message for message in checker.failures))

    def test_spectator_sees_a_revealed_hand(self) -> None:
        # A reveal makes the whole hand public, so a spectator has to read it. The
        # dump records the fact per object in `seatRevealed`, copied from the
        # authoritative session, so the checker does not have to infer it.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = spectator_dump(0)
        rows += [
            row(role="card-face", id=73, seat=0, cardIndex=0, x=ox, y=oy - 220, skin="ddz1_as", seatRevealed=1),
            row(
                role="card-face",
                id=74,
                seat=0,
                cardIndex=1,
                x=ox + cp.OPPONENT_STEP_X,
                y=oy - 220,
                skin="ddz1_3s",
                seatRevealed=1,
            ),
        ]
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("revealed hand card" in note for note in checker.notes))

    def test_spectator_landlord_face_without_reveal_fails(self) -> None:
        # Being the landlord is not the same as having revealed. The mark has to
        # come from the session, so a labelled landlord with seatRevealed=0 is a
        # hidden hand and must fail.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = spectator_dump(0)
        rows += [
            row(role="seat-label", id=70, seat=0, relativeSeat=0, x=ox + cp.SELF_SEAT_LABEL_X,
                y=oy + cp.SELF_SEAT_LABEL_Y, name="LANDLORD", skin="ddz1_transparent"),
            row(role="seat-label", id=71, seat=1, relativeSeat=1, x=ox + cp.OTHER_RIGHT_X + cp.SEAT_LABEL_OFFSET_X,
                y=oy + cp.OTHER_Y, name="FARMER", skin="ddz1_transparent"),
            row(role="seat-label", id=72, seat=2, relativeSeat=2, x=ox + cp.OTHER_LEFT_X - cp.SEAT_LABEL_OFFSET_X,
                y=oy + cp.OTHER_Y, name="FARMER", skin="ddz1_transparent"),
            row(role="card-face", id=73, seat=0, cardIndex=0, x=ox, y=oy - 220, skin="ddz1_as"),
        ]
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("did not reveal" in message for message in checker.failures))

    def test_spectator_missing_leave_fails(self) -> None:
        rows = [entry for entry in spectator_rows() if entry["skin"] != "ddz1_button_leave"]
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("LEAVE" in message for message in checker.failures))

    def test_spectator_played_card_off_centre_fails(self) -> None:
        # A card past the centre row is outside the slide on either rule: the old
        # exact y check and the segment check both reject it.
        rows = spectator_rows()
        rows[1]["y"] = "-40"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("played card" in message for message in checker.failures))

    def test_spectator_played_card_mid_slide_passes(self) -> None:
        # The spectator view runs the same slide as the table view
        # (presentation.cpp: one progress value interpolates both axes), so a dump
        # taken while the card is in flight must not be a failure. The point below
        # is the halfway mark from relative seat 1 to the single centred slot.
        ox, oy = cp.REGION_ORIGIN["table"]
        owner_x, owner_y = cp.SEAT_OFFSET[1]
        progress = 0.5
        owner_world_x = ox + owner_x
        owner_world_y = oy + owner_y
        target_world_x = ox
        target_world_y = oy + cp.TABLE_CENTER_Y
        rows = spectator_rows()
        played = next(entry for entry in rows if entry["role"] == "played-card")
        played["relativeSeat"] = "1"
        played["x"] = str(owner_world_x + (target_world_x - owner_world_x) * progress)
        played["y"] = str(owner_world_y + (target_world_y - owner_world_y) * progress)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertEqual(checker.failures, [])

    def test_spectator_played_card_off_slide_fails(self) -> None:
        # Halfway down the slide but 600 units sideways: even the widest legal row
        # reaches only about 242 units from the axis, so no slot is that far out.
        ox, oy = cp.REGION_ORIGIN["table"]
        owner_x, owner_y = cp.SEAT_OFFSET[1]
        rows = spectator_rows()
        played = next(entry for entry in rows if entry["role"] == "played-card")
        played["relativeSeat"] = "1"
        played["y"] = str(oy + owner_y + ((oy + cp.TABLE_CENTER_Y) - (oy + owner_y)) * 0.5)
        played["x"] = str(ox + 600.0)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("lies off the slide" in message for message in checker.failures))

    # ---- watcher row ------------------------------------------------------
    def test_spectator_leave_uses_the_shared_corner(self) -> None:
        ox, oy = cp.REGION_ORIGIN["table"]
        self.assertEqual((cp.SPECTATOR_LEAVE_X, cp.SPECTATOR_LEAVE_Y), (cp.TABLE_LEAVE_X, cp.TABLE_LEAVE_Y))
        rows = spectator_rows()
        leave = next(entry for entry in rows if entry["skin"] == "ddz1_button_leave")
        self.assertAlmostEqual(float(leave["x"]), ox + cp.TABLE_LEAVE_X)
        self.assertAlmostEqual(float(leave["y"]), oy + cp.TABLE_LEAVE_Y)

    def test_spectator_leave_in_the_old_centre_spot_fails(self) -> None:
        # The defect the user reported: LEAVE drawn where the centre seat's hand is.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = spectator_rows()
        leave = next(entry for entry in rows if entry["skin"] == "ddz1_button_leave")
        leave["x"], leave["y"] = str(ox), str(oy + 90)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("spectator LEAVE at" in message for message in checker.failures))

    def test_watcher_counts_pass(self) -> None:
        # 0 watchers is legal (nobody watches yet); 1 and 5 are the ordinary cases;
        # a fifth plus the indicator is the crowded case. Six objects never exist:
        # the sixth slot is the indicator itself.
        for count, overflow in ((0, False), (1, False), (4, False), (5, False), (5, True)):
            write_dump(self.dir, "projection-spectator-client1", spectator_dump(count, overflow=overflow))
            checker = self.checker()
            checker.check_spectator(1)
            self.assertEqual(checker.failures, [], f"{count} watchers, overflow={overflow}")

    def test_watcher_positions_are_the_outer_arc(self) -> None:
        rows = spectator_dump(5, overflow=True)
        watchers = [entry for entry in rows if entry["role"] == "spectator-avatar"]
        positions = sorted((float(entry["x"]), float(entry["y"])) for entry in watchers)
        ox, oy = cp.REGION_ORIGIN["table"]
        expected = sorted((ox + cp.spectator_offset(index)[0], oy + cp.spectator_offset(index)[1]) for index in range(6))
        self.assertEqual(positions, expected)
        # The reserved seventh position never carries an object. It is the point
        # that closes the arc on the axis, not a slot of its own.
        self.assertNotIn((ox + cp.SPECTATOR_ARC_RX, oy + cp.SPECTATOR_ARC_CENTER_Y), positions)

    def test_legacy_dump_without_pose_columns_passes(self) -> None:
        # A dump written before the pose columns existed has no direction/jumped/
        # emote/attackTick keys; the checker has to read them as neutral.
        write_legacy_dump(self.dir, "projection-spectator-client1", spectator_dump(5))
        rows = cp.load_dump(self.dir, "projection-spectator-client1")
        self.assertNotIn("direction", rows[0])
        checker = self.checker()
        checker.check_spectator(1)
        self.assertEqual(checker.failures, [])

    def test_overflow_with_a_real_name_fails(self) -> None:
        rows = spectator_dump(5, overflow=True)
        next(entry for entry in rows if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW))["name"] = "watcher6"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("overflow indicator name" in message for message in checker.failures))

    def test_overflow_with_a_real_skin_fails(self) -> None:
        rows = spectator_dump(5, overflow=True)
        next(entry for entry in rows if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW))["skin"] = "ddz1_default"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("overflow indicator uses skin" in message for message in checker.failures))

    def test_overflow_carrying_a_pose_fails(self) -> None:
        for key, value in (("emote", "2"), ("direction", "-1"), ("jumped", "1")):
            rows = spectator_dump(5, overflow=True)
            next(entry for entry in rows if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW))[key] = value
            write_dump(self.dir, "projection-spectator-client1", rows)
            checker = self.checker()
            checker.check_spectator(1)
            self.assertTrue(
                any(f"overflow indicator carries {key}" in message for message in checker.failures), f"key {key}"
            )

    def test_two_overflow_indicators_fail(self) -> None:
        rows = spectator_dump(5, overflow=True)
        twin = dict(overflow_row())
        twin["id"] = "58"  # distinct id, so only the duplicate indicator rule can fire
        rows.append(twin)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("overflow indicator" in message and "expected at most 1" in message for message in checker.failures))

    def test_overflow_without_crowd_fails(self) -> None:
        # Four watchers and an indicator: nobody was pushed out, so nothing may say so.
        rows = spectator_dump(4, overflow=True)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("at most five watchers exist" in message for message in checker.failures))

    def test_watcher_slot_beyond_the_row_fails(self) -> None:
        rows = spectator_dump(5)
        extra = watcher_row(0)
        extra.update({"id": "70", "cardIndex": "6"})
        rows.append(extra)
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("slot index 6" in message for message in checker.failures))

    def test_watcher_slot_gap_fails(self) -> None:
        # Slots 0 and 2 without 1 would leave a hole in the side column.
        rows = spectator_rows()
        rows.append(watcher_row(0))
        rows.append(watcher_row(2))
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("contiguous run" in message for message in checker.failures))

    def test_duplicate_projected_id_fails(self) -> None:
        rows = spectator_dump(5)
        next(entry for entry in rows if entry["cardIndex"] == "1")["id"] = "60"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("duplicate projected id" in message for message in checker.failures))

    def test_watcher_offsets_follow_the_source(self) -> None:
        # An outer arc around the table centre, not two straight columns: the left
        # three slots take the negative x side and the right three are the mirror
        # image. Checking the formula rather than a literal table keeps the checker
        # and presentation.cpp (CLayout::SpectatorOffset) in step.
        for index in range(cp.SPECTATOR_POSITIONS):
            radians = math.radians(cp.SPECTATOR_ARC_ANGLES[index])
            outward = cp.SPECTATOR_ARC_RX * math.cos(radians)
            x = outward if index >= 3 else -outward
            y = cp.SPECTATOR_ARC_CENTER_Y - cp.SPECTATOR_ARC_RY * math.sin(radians)
            self.assertEqual(cp.spectator_offset(index), (x, y))
        # The left arc is left of the axis, the right arc right of it.
        self.assertLess(cp.spectator_offset(0)[0], 0.0)
        self.assertLess(cp.spectator_offset(2)[0], 0.0)
        self.assertGreater(cp.spectator_offset(3)[0], 0.0)
        self.assertGreater(cp.spectator_offset(cp.SPECTATOR_OVERFLOW)[0], 0.0)
        # Mirror images, and every real slot further from the table centre than the
        # wood of the table (360 units).
        for index in range(3):
            x, y = cp.spectator_offset(index)
            mirror_x, mirror_y = cp.spectator_offset(5 - index)
            self.assertAlmostEqual(x, -mirror_x, places=6)
            self.assertAlmostEqual(y, mirror_y, places=6)
            distance = math.hypot(x, y - cp.SPECTATOR_ARC_CENTER_Y)
            self.assertGreater(distance, cp.SPECTATOR_MIN_RADIUS)
        # The reserved seventh position closes the arc on the axis and out of range
        # reads as the origin.
        self.assertEqual(cp.spectator_offset(cp.SPECTATOR_POSITIONS - 1), (cp.SPECTATOR_ARC_RX, cp.SPECTATOR_ARC_CENTER_Y))
        self.assertEqual(cp.spectator_offset(cp.SPECTATOR_POSITIONS), (0.0, 0.0))
        self.assertEqual(cp.spectator_offset(-1), (0.0, 0.0))

    # ---- watcher row across viewers and the handoff ------------------------
    def write_log(self, text: str) -> None:
        with open(self.log, "w", encoding="utf-8") as handle:
            handle.write(text)

    def handoff_log(self, *, with_handoff: bool = True, name: str = "AI A", bot_action: bool = True) -> str:
        lines = [
            "doudizhu: controller initialized; seat_count=3",
            "doudizhu: resource room enter; client_id=0",
            "doudizhu: resource load done; client_id=0",
            "doudizhu: lobby entry confirmed; client_id=0",
            "doudizhu: flow change; client_id=0 flow=1 region=lobby",
            "doudizhu: seat assigned; client_id=0 seat=0",
        ]
        if with_handoff:
            lines.append("doudizhu: seat handoff; seat=0 client_id=0 state=PLAYING hand=17")
            lines.append(f"doudizhu: handoff identity; seat=0 name={name} skin=default")
        lines.append("doudizhu-test: test handoff complete; client_id=0 seat=0 tick=1200")
        if bot_action:
            lines.append("doudizhu: bot action; seat=0 state=PLAYING think_ticks=50 level=advanced type=play")
        lines.append("doudizhu-test: spectator action driven; client_id=1 direction=1 jump=0 tick=1300")
        lines.append("doudizhu-test: emoticon routed; sender=1 receiver=2 visual_id=61 tick=1400")
        return "\n".join(lines) + "\n"

    def handoff_dumps(
        self,
        *,
        table_name: str = "AI A",
        lobby_name: str = "AI A",
        pose: bool = True,
        table_tick: int = 1500,
        lobby_tick: int = 1300,
        look_seats: dict[int, int] | None = None,
    ) -> None:
        seats = {0: 1, 1: 2, 2: 0, 3: 1, 4: 2} if look_seats is None else look_seats
        seat_rows = table_rows(0)
        own_avatar = next(entry for entry in seat_rows if entry["role"] == "avatar" and entry["seat"] == "0")
        own_avatar["name"] = table_name
        # The identity rule only speaks about snapshots at or after the handoff, so
        # the fixture row has to be stamped with a tick past it.
        own_avatar["tick"] = str(table_tick)
        # A seated view carries the same watcher row as a watcher view: same five
        # identities, same arc, and the same authoritative watched seat drawn from
        # this viewer's own angle.
        for index in range(cp.SPECTATORS_SHOWN):
            seat_rows.append(
                watcher_row(index, tick=table_tick, viewer_seat=0, look_seat=seats.get(index, -1))
            )
        seat_rows.append(overflow_row(tick=table_tick))
        write_dump(self.dir, "projection-viewer0-client0", seat_rows)
        lobby = lobby_rows()
        own_thumb = next(entry for entry in lobby if entry["role"] == "lobby-avatar" and entry["seat"] == "0")
        own_thumb["name"] = lobby_name
        own_thumb["tick"] = str(lobby_tick)
        write_dump(self.dir, "projection-lobby-client0", lobby)
        watchers = spectator_dump(5, overflow=True, tick=table_tick, look_seats=seats)
        if pose:
            # Only the watcher object carries the pose; the card and button rows keep
            # their own neutral columns.
            next(
                entry
                for entry in watchers
                if entry["role"] == "spectator-avatar" and entry["cardIndex"] == "0"
            )["direction"] = "1"
        write_dump(self.dir, "projection-spectator-client1", watchers)
        # The second viewer sees the same list in the same order.
        write_dump(self.dir, "projection-spectator-client2", [dict(entry) for entry in watchers])

    def test_table_rows_before_the_handoff_are_not_read_as_the_ai_identity(self) -> None:
        # The real failure this rule was written for: a run whose only table dump
        # predates the handoff must say the table side was not observed, not that
        # the AI identity is wrong.
        self.write_log(self.handoff_log())
        os.remove(self.log)
        self.write_log(self.handoff_log())
        self.handoff_dumps(table_name="player0", table_tick=800, look_seats={})
        # Every watcher dump is stamped before the handoff too, so nothing in the
        # run observed the table after the seat changed hands.
        write_dump(self.dir, "projection-spectator-client1", [entry for entry in spectator_dump(5, tick=700)])
        write_dump(self.dir, "projection-spectator-client2", [entry for entry in spectator_dump(5, tick=700)])
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(
            any("the table side was not observed" in message for message in checker.failures),
            checker.failures,
        )
        self.assertFalse(any("table avatar of handed off seat 0 reads" in message for message in checker.failures))

    def test_spectator_dump_carries_the_table_side_after_the_handoff(self) -> None:
        # The run the fix was written for: the human left at the handoff, so no
        # seated dump exists afterwards, but every watcher dump still holds the
        # table avatars. Those rows are the table side evidence.
        self.write_log(self.handoff_log())
        watchers = spectator_dump(5, tick=1500, look_seats={0: 1, 1: 2, 2: 0, 3: 1, 4: 2})
        # A pose the driver reported has to be visible somewhere, and the pose lives
        # on the watcher objects, so the first watcher is turned to the right.
        next(
            entry for entry in watchers if entry["role"] == "spectator-avatar" and entry["cardIndex"] == "0"
        )["direction"] = "1"
        ox, oy = cp.REGION_ORIGIN["table"]
        table_group = [
            row(role="avatar", tick=1500, id=40, seat=0, relativeSeat=0, x=ox, y=oy, name="AI A", skin="default"),
            row(
                role="avatar",
                tick=1500,
                id=41,
                seat=1,
                relativeSeat=1,
                x=ox + cp.OTHER_RIGHT_X,
                y=oy + cp.OTHER_Y,
                name="AI B",
                skin="default",
            ),
            row(
                role="avatar",
                tick=1500,
                id=42,
                seat=2,
                relativeSeat=2,
                x=ox + cp.OTHER_LEFT_X,
                y=oy + cp.OTHER_Y,
                name="AI C",
                skin="default",
            ),
        ]
        write_dump(self.dir, "projection-spectator-client1", watchers + table_group)
        write_dump(self.dir, "projection-spectator-client2", [dict(entry) for entry in watchers + table_group])
        lobby = lobby_rows()
        own_thumb = next(entry for entry in lobby if entry["role"] == "lobby-avatar" and entry["seat"] == "0")
        own_thumb["name"] = "AI A"
        own_thumb["tick"] = "1500"
        write_dump(self.dir, "projection-lobby-client0", lobby)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("table avatar of seat 0 reads 'AI A'" in note for note in checker.notes))

    def test_pre_handoff_player_name_does_not_mask_a_correct_post_handoff_row(self) -> None:
        # An old row naming the human is legal: only the rows at or after the
        # handoff are the claim.
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        old = table_rows(0)
        next(entry for entry in old if entry["role"] == "avatar" and entry["seat"] == "0")["name"] = "player0"
        write_dump(self.dir, "projection-viewer0-client0-t800-step1", old)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("table avatar of seat 0 reads 'AI A'" in note for note in checker.notes))

    def test_handoff_without_completion_tick_fails(self) -> None:
        self.write_log(self.handoff_log().replace(
            "doudizhu-test: test handoff complete; client_id=0 seat=0 tick=1200\n", ""
        ))
        self.handoff_dumps()
        checker = self.checker()
        checker.check_handoff_identity("spectator sequence")
        self.assertTrue(any("its tick is unknown" in message for message in checker.failures))

    def test_handoff_and_watcher_sequence_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])

    def test_handoff_only_checks_are_skipped_without_the_marker(self) -> None:
        # The watcher row is compared in every run, because both table views build
        # it. Only the handoff specific checks need the driver's marker.
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(3))
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, count=3, overflow=False, tick=0))
        checker = self.checker()  # BASE_LOG has no marker
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("handoff checks were skipped" in note for note in checker.notes))
        self.assertTrue(any("seated view of seat 0" in note and "watcher gaze(s) compared" in note for note in checker.notes))

    def test_seated_empty_watcher_row_fails_against_a_spectator_row(self) -> None:
        # A seated view that draws nobody while a watcher view of the same moment
        # draws the public row is the bug this whole check exists for.
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=0))
        write_dump(self.dir, "projection-viewer0-client0", table_rows(0))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(
            any("both views have to draw the same watchers" in message for message in checker.failures),
            checker.failures,
        )

    def test_watcher_row_signature_mismatch_fails(self) -> None:
        # The overflow indicator is part of the public row: dropping it in one view
        # is a mismatch, not a shorter list that still passes.
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=0))
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, overflow=False, tick=0))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("both views have to draw the same watchers" in message for message in checker.failures))

    def test_seated_watcher_row_is_accepted_and_matches_the_spectator_arc(self) -> None:
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=0))
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, tick=0))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(
            any("1 seated view(s) listed the same 5 watchers" in note for note in checker.notes), checker.notes
        )

    def test_seated_pairing_uses_the_same_moment_not_the_last_dump(self) -> None:
        # The real run this was written for: the player left the table at the handoff
        # while only one watcher had entered, and the bare spectator dumps were later
        # overwritten with all six. Comparing one against the other would report a
        # mismatch that never existed at any single tick.
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, count=1, overflow=False, tick=1094))
        write_dump(self.dir, "projection-spectator-client1-t1088-step0", spectator_dump(1, tick=1088))
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=4004))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [], checker.failures)

    def test_seated_pairing_still_fails_at_the_same_moment(self) -> None:
        # The same layout, but the mismatch is inside the pairing window: then it is
        # real and has to be reported.
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, count=1, overflow=False, tick=1094))
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=1090))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("both views have to draw the same watchers" in message for message in checker.failures))

    def test_seated_watcher_gaze_rotates_with_the_viewer(self) -> None:
        # One authoritative decision: every watcher looks at seat 1. Each viewer has
        # to redraw that at its own angle, which the checker recovers from the row.
        seats = {0: 1, 1: 1, 2: 1, 3: 1, 4: 1}
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=1500, look_seats=seats))
        for seat in range(3):
            write_dump(self.dir, f"projection-viewer{seat}-client{seat}", seated_dump(seat, tick=1500, look_seats=seats))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        for seat in range(3):
            self.assertTrue(
                any(f"seated view of seat {seat}" in note and "watcher gaze(s) compared" in note for note in checker.notes),
                checker.notes,
            )

    def test_seated_watcher_gaze_at_another_seat_fails(self) -> None:
        # Seat 0 sees the same five watchers, but its row says they look at seat 2
        # while the spectator view says seat 1: the rotation is wrong.
        seats = {0: 1, 1: 1, 2: 1, 3: 1, 4: 1}
        rotated = {0: 2, 1: 2, 2: 2, 3: 2, 4: 2}
        write_dump(self.dir, "projection-spectator-client1", spectator_dump(5, overflow=True, tick=1500, look_seats=seats))
        write_dump(self.dir, "projection-viewer0-client0", seated_dump(0, tick=1500, look_seats=rotated))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("the gaze has to rotate with the viewer" in message for message in checker.failures))

    def test_seated_watcher_aiming_at_no_seat_fails(self) -> None:
        # A continuous gaze between seats or outside the table is legal now:
        # only a zero vector is rejected because it carries no direction.
        rows = seated_dump(0, tick=1500)
        next(
            entry for entry in rows if entry["role"] == "spectator-avatar" and entry["cardIndex"] == "0"
        ).update({"targetX": "50", "targetY": "50"})
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [], checker.failures)

        rows = seated_dump(0, tick=1500)
        next(
            entry for entry in rows if entry["role"] == "spectator-avatar" and entry["cardIndex"] == "0"
        ).update({"targetX": "0", "targetY": "0"})
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("not a unit vector" in message for message in checker.failures))

    def test_seated_watcher_unrotated_continuous_gaze_fails(self) -> None:
        # Continuous look points are mapped through the seat triangle, so an
        # off-seat gaze copied from the spectator frame without rotating must fail.
        midpoint = (0.0, -130.0)
        outside = (340.0, -420.0)
        spectator = spectator_dump(5, overflow=True, tick=1500)
        for index, entry in enumerate(cp.Checker.spectator_rows(self.checker(), spectator)):
            if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW):
                continue
            point = midpoint if index % 2 == 0 else outside
            entry["targetX"], entry["targetY"] = (str(value) for value in cp.gaze_for_point(index, point[0], point[1], -1))
        write_dump(self.dir, "projection-spectator-client1", spectator)
        for seat in (0, 1, 2):
            rows = seated_dump(seat, tick=1500)
            for index, entry in enumerate(cp.Checker.spectator_rows(self.checker(), rows)):
                if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW):
                    continue
                point = midpoint if index % 2 == 0 else outside
                entry["targetX"], entry["targetY"] = (
                    str(value) for value in cp.gaze_for_point(index, point[0], point[1], seat)
                )
            write_dump(self.dir, f"projection-viewer{seat}-client{seat}", rows)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [], checker.failures)

        # Break the rotation: seat 1 copies the canonical spectator gaze unchanged.
        rows = seated_dump(1, tick=1500)
        for index, entry in enumerate(cp.Checker.spectator_rows(self.checker(), rows)):
            if entry["cardIndex"] == str(cp.SPECTATOR_OVERFLOW):
                continue
            point = midpoint if index % 2 == 0 else outside
            entry["targetX"], entry["targetY"] = (
                str(value) for value in cp.gaze_for_point(index, point[0], point[1], -1)
            )
        write_dump(self.dir, "projection-viewer1-client1", rows)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(
            any("the gaze has to rotate with the viewer" in message for message in checker.failures),
            checker.failures,
        )

    def test_chinese_button_skins_pass_all_stages(self) -> None:
        # The resource room: LOAD and VERIFY in Chinese.
        for button in ("load", "verify"):
            rows = resource_rows(full=True, language="zh")
            buttons = [entry for entry in rows if entry["role"] == "button"]
            self.assertEqual(len(buttons), 1)
            buttons[0]["skin"] = f"ddz1_button_zh_{button}"
            write_dump(self.dir, "projection-resource-client0", rows)
            checker = self.checker()
            checker.check_resource(0)
            self.assertEqual(checker.failures, [], f"resource {button}: {checker.failures}")

        # The verification room: CONFIRM in Chinese.
        rows = verification_rows()
        confirm = next(entry for entry in rows if entry["skin"] == "ddz1_button_confirm")
        confirm["skin"] = "ddz1_button_zh_confirm"
        write_dump(self.dir, "projection-verification-client0", rows)
        checker = self.checker()
        checker.check_verification(0)
        self.assertEqual(checker.failures, [], checker.failures)

        # The lobby: JOIN and SPECTATE in Chinese.
        rows = lobby_rows()
        for entry in rows:
            if entry["skin"] == "ddz1_button_join":
                entry["skin"] = "ddz1_button_zh_join"
            elif entry["skin"] == "ddz1_button_spectate":
                entry["skin"] = "ddz1_button_zh_spectate"
        write_dump(self.dir, "projection-lobby-client0", rows)
        checker = self.checker()
        checker.check_lobby(0)
        self.assertEqual(checker.failures, [], checker.failures)

        # The table: phase button and LEAVE in Chinese.
        for seat in range(3):
            rows = table_rows(seat)
            for entry in rows:
                if entry["skin"] == "ddz1_button_play":
                    entry["skin"] = "ddz1_button_zh_play"
                elif entry["skin"] == "ddz1_button_leave":
                    entry["skin"] = "ddz1_button_zh_leave"
            write_dump(self.dir, f"projection-viewer{seat}-client0", rows)
            checker = self.checker()
            checker.check_table(seat, 0)
            self.assertEqual(checker.failures, [], f"table seat {seat}: {checker.failures}")

        # The spectator view: LEAVE in Chinese.
        rows = spectator_rows()
        for entry in rows:
            if entry["skin"] == "ddz1_button_leave":
                entry["skin"] = "ddz1_button_zh_leave"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertEqual(checker.failures, [], checker.failures)

    def test_sequence_needs_a_spectator_dump(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        os.remove(os.path.join(self.dir, "projection-spectator-client1.csv"))
        os.remove(os.path.join(self.dir, "projection-spectator-client2.csv"))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no spectator dump was written" in message for message in checker.failures))

    def test_viewer_order_mismatch_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        other = spectator_dump(5, tick=1500)
        first, second = other[3], other[4]
        first["name"], second["name"] = second["name"], first["name"]
        write_dump(self.dir, "projection-spectator-client2", other)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("another viewer lists" in message for message in checker.failures))

    def test_viewer_with_a_shorter_list_fails(self) -> None:
        # The fifth slot is public data: a viewer that shows four while another
        # shows five is out of step with the server, whatever the reason.
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        write_dump(self.dir, "projection-spectator-client2", spectator_dump(4, tick=1500))
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("another viewer lists" in message for message in checker.failures))
    def test_missing_seat_handoff_line_fails(self) -> None:
        self.write_log(self.handoff_log(with_handoff=False))
        self.handoff_dumps()
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no 'seat handoff' line" in message for message in checker.failures))

    def test_handoff_identity_naming_the_player_fails(self) -> None:
        self.write_log(self.handoff_log(name="player0"))
        self.handoff_dumps()
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("handoff identity of seat 0" in message for message in checker.failures))

    def test_table_avatar_keeping_the_player_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps(table_name="player0")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("table avatar of handed off seat 0" in message for message in checker.failures))

    def test_lobby_avatar_keeping_the_player_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps(lobby_name="player0")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("lobby avatar of handed off seat 0" in message for message in checker.failures))

    def test_handoff_without_bot_action_fails(self) -> None:
        self.write_log(self.handoff_log(bot_action=False))
        self.handoff_dumps()
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("never acted through the server bot" in message for message in checker.failures))

    def test_driven_pose_that_stays_neutral_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps(pose=False)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no snapshot carries a non neutral" in message for message in checker.failures))

    def test_driven_pose_seen_in_history_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps(pose=False)
        moved = spectator_dump(5, tick=1400)
        next(
            entry for entry in moved if entry["role"] == "spectator-avatar" and entry["cardIndex"] == "2"
        )["jumped"] = "1"
        write_dump(self.dir, "projection-spectator-client1-t1400-step3", moved)
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])

    def test_emoticon_for_an_unknown_id_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write("doudizhu-test: emoticon routed; sender=1 receiver=2 visual_id=999 tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no snapshot of that receiver carries a watcher" in message for message in checker.failures))

    def test_emoticon_for_the_overflow_row_fails(self) -> None:
        # 59 is the indicator's id: a bubble aimed at it would land on "超出5个".
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        rows = spectator_dump(5, overflow=True, tick=1500)
        write_dump(self.dir, "projection-spectator-client2", rows)
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write("doudizhu-test: emoticon routed; sender=1 receiver=2 visual_id=59 tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no snapshot of that receiver carries a watcher" in message for message in checker.failures))

    def test_emoticon_routed_before_the_snapshot_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("routed to client 2 as id 61" in note for note in checker.notes))

    def test_emoticon_routed_to_a_seated_receivers_spectator_row_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        # A seated receiver (client 0) sees the same spectator row as watcher
        # clients: a bubble routed to watcher 1's projected id (61) lands on the
        # SPECTATOR_AVATAR row of projection-viewer0-client0.csv.
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write("doudizhu-test: emoticon routed; sender=1 receiver=0 visual_id=61 tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("routed to client 0 as id 61" in note for note in checker.notes))

    def test_emoticon_routed_to_a_seat_avatar_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        rows = cp.load_dump(self.dir, "projection-viewer0-client0")
        for entry in rows:
            entry["tick"] = "1500"
        write_dump(self.dir, "projection-viewer0-client0", rows)
        # Opponent seat 1's avatar in projection-viewer0-client0.csv has id 31.
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write("doudizhu-test: emoticon routed; sender=1 receiver=0 visual_id=31 tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any("routed to client 0 as id 31" in note for note in checker.notes))

    def test_emoticon_routed_to_a_lobby_avatar_passes(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        lobby = lobby_rows()
        lobby_avatar = next(entry for entry in lobby if entry["role"] == "lobby-avatar" and entry["seat"] == "1")
        lobby_id = int(lobby_avatar["id"])
        lobby_avatar["tick"] = "1500"
        write_dump(self.dir, "projection-lobby-client5", lobby)
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write(f"doudizhu-test: emoticon routed; sender=1 receiver=5 visual_id={lobby_id} tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertEqual(checker.failures, [])
        self.assertTrue(any(f"routed to client 5 as id {lobby_id}" in note for note in checker.notes))

    def test_emoticon_routed_to_a_non_person_object_fails(self) -> None:
        self.write_log(self.handoff_log())
        self.handoff_dumps()
        # A card id in the seated receiver's snapshot is not a person object.
        seat_rows = table_rows(0)
        card = next(entry for entry in seat_rows if entry["role"] in ("card-face", "card-back", "button"))
        card_id = int(card["id"])
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write(f"doudizhu-test: emoticon routed; sender=1 receiver=0 visual_id={card_id} tick=1400\n")
        checker = self.checker()
        checker.check_spectator_sequence()
        self.assertTrue(any("no snapshot of that receiver carries a watcher" in message for message in checker.failures))

    # ---- seated table -----------------------------------------------------
    def test_table_each_seat_passes(self) -> None:
        for seat in range(3):
            write_dump(self.dir, f"projection-viewer{seat}-client0", table_rows(seat))
            checker = self.checker()
            checker.check_table(seat, 0)
            self.assertEqual(checker.failures, [], f"seat {seat}")

    def test_table_own_avatar_not_at_table_origin_fails(self) -> None:
        rows = table_rows(0)
        rows[0]["x"] = str(cp.REGION_ORIGIN["lobby"][0])  # the lobby origin, the classic M1 leftover
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("table origin" in message for message in checker.failures))

    def test_table_rotated_seat_mismatch_fails(self) -> None:
        rows = table_rows(1)
        rows[1]["seat"] = str(rows[2]["seat"])  # relative 1 carrying the wrong seat
        write_dump(self.dir, "projection-viewer1-client0", rows)
        checker = self.checker()
        checker.check_table(1, 0)
        self.assertTrue(any("carries seat" in message for message in checker.failures))

    def test_table_foreign_card_face_fails(self) -> None:
        rows = table_rows(0)
        next(entry for entry in rows if entry["role"] == "card-face")["seat"] = "2"
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("did not reveal" in message for message in checker.failures))

    def test_table_sees_a_revealed_hand(self) -> None:
        # A seated viewer reads its own hand and, once a seat revealed, that hand
        # as well. The mark is the session fact the controller copied into the
        # dump, not a guess from the seat label.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = table_rows(0)
        rows += [
            row(role="card-face", id=46, seat=1, cardIndex=0, x=ox + cp.OTHER_RIGHT_X, y=oy + cp.OTHER_Y - 220,
                skin="ddz1_as", seatRevealed=1),
            row(role="card-face", id=47, seat=1, cardIndex=1, x=ox + cp.OTHER_RIGHT_X + cp.OPPONENT_STEP_X,
                y=oy + cp.OTHER_Y - 220, skin="ddz1_3s", seatRevealed=1),
        ]
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [])

    def test_table_sees_a_farmer_hand_fails(self) -> None:
        # Relative seat 2 is a farmer in `table_rows`, so its faces stay hidden.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = table_rows(0)
        rows.append(
            row(role="card-face", id=47, seat=2, cardIndex=0, x=ox + cp.OTHER_LEFT_X, y=oy + cp.OTHER_Y - 220,
                skin="ddz1_3s", seatRevealed=1)
        )
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        # seatRevealed only reports what the session says; a reveal mark on a
        # farmer contradicts the role plate of the same snapshot and is rejected.
        self.assertTrue(any("role plate says FARMER" in message for message in checker.failures))

    def test_table_landlord_back_after_reveal_fails(self) -> None:
        # A revealed seat shows faces. A back of that seat in the same snapshot is
        # the projection contradicting the session, not a legal intermediate state.
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = table_rows(0)
        rows.append(
            row(
                role="card-back",
                id=48,
                seat=1,
                cardIndex=5,
                x=ox + cp.OTHER_RIGHT_X,
                y=oy + cp.OTHER_Y + cp.OPPONENT_FIRST_ROW_Y,
                skin="ddz1_back",
                seatRevealed=1,
            )
        )
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("although that seat revealed its hand" in message for message in checker.failures))

    def test_table_delegate_button_above_leave_passes(self) -> None:
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = table_rows(0)
        delegate = next(entry for entry in rows if entry["skin"] == "ddz1_button_auto")
        self.assertAlmostEqual(float(delegate["x"]), ox + cp.TABLE_LEAVE_X)
        self.assertAlmostEqual(float(delegate["y"]), oy + cp.DELEGATE_BUTTON_Y)
        self.assertLess(float(delegate["y"]), oy + cp.TABLE_LEAVE_Y)
        self.assertGreater(cp.TABLE_LEAVE_Y - cp.DELEGATE_BUTTON_Y, 2.0 * cp.BUTTON_HIT_RADIUS)
        self.assertGreater(abs(cp.DELEGATE_BUTTON_Y - cp.TABLE_CENTER_Y), cp.BUTTON_HIT_RADIUS)
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [], checker.failures)

    def test_table_delegate_button_in_play_row_fails(self) -> None:
        ox, oy = cp.REGION_ORIGIN["table"]
        rows = table_rows(0)
        delegate = next(entry for entry in rows if entry["skin"] == "ddz1_button_auto")
        delegate["x"], delegate["y"] = str(ox + (-96.0)), str(oy + (-84.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("delegate button at" in message for message in checker.failures))

    def test_table_delegate_button_missing_is_a_note(self) -> None:
        rows = [entry for entry in table_rows(0) if entry["skin"] != "ddz1_button_auto"]
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [], checker.failures)
        self.assertTrue(any("no Auto/Resume delegate button" in note for note in checker.notes))

    # ---- played card slide ------------------------------------------------
    def played_row(self, relative: int, x: float, y: float) -> dict[str, str]:
        ox, oy = cp.REGION_ORIGIN["table"]
        return row(role="played-card", id=42, seat=0, relativeSeat=relative, cardIndex=0, x=ox + x, y=oy + y, skin="ddz1_ks")

    def test_played_card_slide_start_mid_and_end_pass(self) -> None:
        # Owner relative seat 1 sits at (180, -260), the row at (0, -100).
        for progress in (0.0, 0.5, 1.0):
            rows = table_rows(0)
            rows = [entry for entry in rows if entry["role"] != "played-card"]
            rows.append(
                self.played_row(
                    1,
                    cp.OTHER_RIGHT_X * (1.0 - progress),
                    cp.OTHER_Y + (cp.TABLE_CENTER_Y - cp.OTHER_Y) * progress,
                )
            )
            write_dump(self.dir, "projection-viewer0-client0", rows)
            checker = self.checker()
            checker.check_table(0, 0)
            self.assertEqual(checker.failures, [], f"progress {progress}")

    def test_played_card_off_slide_fails(self) -> None:
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(1, 0.0, -180.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("off the slide" in message for message in checker.failures))

    def test_played_card_beyond_owner_fails(self) -> None:
        # Behind the owner seat, i.e. a negative progress that no animation frame has.
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(1, 200.0, -300.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("between" in message for message in checker.failures))

    def test_played_card_past_centre_fails(self) -> None:
        # Own seat slides from y=0 to y=-100, so y=-140 is past the row.
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(0, 0.0, -140.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("between" in message for message in checker.failures))

    def test_played_card_invalid_relative_seat_fails(self) -> None:
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(7, 0.0, -100.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("relative seat 7" in message for message in checker.failures))

    def test_played_card_landing_requires_history_when_dump_is_mid_slide(self) -> None:
        # A dump taken mid slide is legal; the landing is then asserted over history.
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(1, 80.0, -180.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        write_dump(self.dir, "projection-viewer0-client0-t100-step1", rows)
        landed = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        landed.append(self.played_row(1, 0.0, -100.0))
        write_dump(self.dir, "projection-viewer0-client0-t140-step2", landed)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertEqual(checker.failures, [])

    def test_played_card_never_landing_fails(self) -> None:
        rows = [entry for entry in table_rows(0) if entry["role"] != "played-card"]
        rows.append(self.played_row(1, 80.0, -180.0))
        write_dump(self.dir, "projection-viewer0-client0", rows)
        write_dump(self.dir, "projection-viewer0-client0-t100-step1", rows)
        write_dump(self.dir, "projection-viewer0-client0-t140-step2", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("no played card landed" in message for message in checker.failures))

    # ---- log --------------------------------------------------------------
    def test_log_think_ticks_must_be_50(self) -> None:
        with open(self.log, "a", encoding="utf-8") as handle:
            handle.write("2026-01-01 I doudizhu: bot action; seat=0 state=PLAYING think_ticks=5\n")
        checker = self.checker()
        checker.check_log()
        self.assertTrue(any("think_ticks=50" in message for message in checker.failures))

    def test_log_missing_controller_fails(self) -> None:
        with open(self.log, "w", encoding="utf-8") as handle:
            handle.write("nothing useful\n")
        checker = self.checker()
        checker.check_log()
        self.assertTrue(any("controller initialized" in message for message in checker.failures))

    def test_log_never_reaching_lobby_fails(self) -> None:
        with open(self.log, "w", encoding="utf-8") as handle:
            handle.write(
                "controller initialized\n"
                "resource load done; client_id=0\n"
                "flow change; client_id=0 flow=0 region=resource\n"
            )
        checker = self.checker()
        checker.check_log()
        self.assertTrue(any("region=lobby" in message for message in checker.failures))

    # ---- dump discovery ---------------------------------------------------
    def test_find_clients_ignores_history_and_demo_files(self) -> None:
        write_dump(self.dir, "projection-spectator-client2", spectator_rows())
        write_dump(self.dir, "projection-spectator-client2-t120-step1", spectator_rows())
        write_dump(self.dir, "projection-spectator", spectator_rows())
        self.assertEqual(cp.find_clients(self.dir, "spectator"), [2])

    def test_missing_directory_exits_2(self) -> None:
        saved = sys.argv
        sys.argv = ["check_projection.py", "--dir", os.path.join(self.dir, "absent")]
        try:
            self.assertEqual(cp.main(), 2)
        finally:
            sys.argv = saved

    def test_empty_stage_exits_3_not_0(self) -> None:
        saved = sys.argv
        sys.argv = ["check_projection.py", "--dir", self.dir]
        try:
            self.assertEqual(cp.main(), 3)
        finally:
            sys.argv = saved

    def test_full_synthetic_run_passes(self) -> None:
        write_dump(self.dir, "projection-language-client0", language_rows())
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=True))
        write_dump(self.dir, "projection-verification-client0", verification_rows())
        write_dump(self.dir, "projection-lobby-client0", lobby_rows())
        write_dump(self.dir, "projection-viewer0-client0", table_rows(0))
        write_dump(self.dir, "projection-spectator-client1", spectator_rows())
        saved = sys.argv
        sys.argv = ["check_projection.py", "--dir", self.dir]
        try:
            self.assertEqual(cp.main(), 0)
        finally:
            sys.argv = saved


class LogGateTest(unittest.TestCase):
    """The code room gate, read from a server log.

    These fixtures are SYNTHETIC log text, not server output. They exist because the
    gate is a property of the event order of one client, which a single projection
    dump cannot show.
    """

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = self._tmp.name
        self.log = os.path.join(self.dir, "server.log")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def write_log(self, text: str) -> None:
        with open(self.log, "w", encoding="utf-8", newline="") as handle:
            handle.write(text)

    def checker(self) -> cp.Checker:
        return cp.Checker(self.dir, self.log)

    def test_accepted_answer_before_the_lobby_entry_passes(self) -> None:
        self.write_log(BASE_LOG)
        checker = self.checker()
        checker.check_log()
        self.assertEqual(checker.failures, [], checker.failures)

    def test_rejection_then_lobby_entry_without_acceptance_fails(self) -> None:
        text = BASE_LOG.replace(
            "2026-01-01 I doudizhu: verification accepted; client_id=0 round=1\n",
            "2026-01-01 I doudizhu: verification rejected; client_id=0 round=2\n",
        )
        self.write_log(text)
        checker = self.checker()
        checker.check_log()
        self.assertTrue(any("after a rejected code" in message for message in checker.failures), checker.failures)

    def test_rejection_then_acceptance_passes(self) -> None:
        text = BASE_LOG.replace(
            "2026-01-01 I doudizhu: verification accepted; client_id=0 round=1\n",
            "2026-01-01 I doudizhu: verification rejected; client_id=0 round=2\n"
            "2026-01-01 I doudizhu: verification accepted; client_id=0 round=2\n",
        )
        self.write_log(text)
        checker = self.checker()
        checker.check_log()
        self.assertEqual(checker.failures, [], checker.failures)

    def test_resource_load_without_any_code_room_fails(self) -> None:
        text = BASE_LOG.replace(
            "2026-01-01 I doudizhu: verification enter; client_id=0 flow=4 region=verification\n",
            "",
        ).replace("2026-01-01 I doudizhu: verification accepted; client_id=0 round=1\n", "")
        self.write_log(text)
        checker = self.checker()
        checker.check_log()
        self.assertTrue(
            any("the lobby entry gate was never exercised" in message for message in checker.failures),
            checker.failures,
        )

    def test_resource_room_disabled_run_is_not_failed(self) -> None:
        # Without the resource room a client goes straight to the lobby, which is the
        # documented behaviour of `sv_ddz_resource_room 0`.
        self.write_log(
            "2026-01-01 I doudizhu: controller initialized; seat_count=3\n"
            "2026-01-01 I doudizhu: lobby entry confirmed; client_id=0\n"
            "2026-01-01 I doudizhu: flow change; client_id=0 flow=1 region=lobby\n",
        )
        checker = self.checker()
        checker.check_log()
        self.assertEqual(checker.failures, [], checker.failures)


class MapGeometryTest(unittest.TestCase):
    """The generator has to agree with the way `CCollision` reads the world.

    These assertions are about the *source* of the map and the two runtime lookups,
    not about client pixels. They exist because the previous room set placed its
    anchors at negative world x while `CCollision::GetTile` divides by the tile size
    without an offset, so every room read the tile of column 0 and a character could
    not walk at all. A checker that only read the generator's own mapping could not
    see that defect.
    """

    def setUp(self) -> None:
        import make_map as mm

        self.mm = mm

    def test_regions_match_the_server_origins(self) -> None:
        expected = {
            "resource": (1536.0, 1024.0),
            "lobby": (5632.0, 1024.0),
            "table": (9728.0, 1024.0),
            "verification": (13824.0, 1024.0),
            "language": (17920.0, 1024.0),
        }
        self.assertEqual({region["name"]: region["origin"] for region in self.mm.REGIONS}, expected)
        self.assertEqual(cp.REGION_ORIGIN, expected)
        for name, origin in expected.items():
            self.assertGreater(origin[0] - self.mm.ROOM_HALF_WIDTH, 0.0, f"{name} reaches the world origin")

    def test_generator_and_runtime_lookups_agree(self) -> None:
        mm = self.mm
        for region in mm.REGIONS:
            origin_x, origin_y = region["origin"]
            expected = mm.tile_of(origin_x, origin_y)
            runtime = (int(origin_x) // mm.TILE_SIZE, int(origin_y) // mm.TILE_SIZE)
            rounded = (math.floor(origin_x + 0.5) // mm.TILE_SIZE, math.floor(origin_y + 0.5) // mm.TILE_SIZE)
            self.assertEqual(runtime, expected, f"{region['name']} GetTile")
            self.assertEqual(rounded, expected, f"{region['name']} GetPureMapIndex")

    def test_room_tiles_are_the_expected_rectangles(self) -> None:
        mm = self.mm
        expected = {
            "resource": (10, 1, 85, 98),
            "lobby": (138, 1, 213, 98),
            "table": (266, 1, 341, 98),
            "verification": (394, 1, 469, 98),
            "language": (522, 1, 597, 98),
        }
        for region in mm.REGIONS:
            rect = mm.room_tiles(region["half_width"], region["origin"][0])
            self.assertEqual(rect, expected[region["name"]], region["name"])
            self.assertGreater(rect[2], rect[0])
            self.assertGreater(rect[3], rect[1])

    def test_generated_tiles_pin_rooms_the_way_the_controller_assumes(self) -> None:
        mm = self.mm
        tiles = mm.pack_tiles(mm.MAP_WIDTH, mm.MAP_HEIGHT)

        def tile_at(world_x: float, world_y: float) -> int:
            x = max(0, min(mm.MAP_WIDTH - 1, int(world_x) // mm.TILE_SIZE))
            y = max(0, min(mm.MAP_HEIGHT - 1, int(world_y) // mm.TILE_SIZE))
            return tiles[(y * mm.MAP_WIDTH + x) * 4]

        for region in mm.REGIONS:
            origin_x, origin_y = region["origin"]
            if region["name"] in ("table", "verification", "language"):
                self.assertEqual(tile_at(origin_x, origin_y), mm.TILE_SOLID, f"{region['name']} anchor")
                for offset_x in (-region["half_width"], 0.0, region["half_width"] - 1.0):
                    for offset_y in (mm.WALL_TOP, mm.TABLE_CY, mm.FLOOR_BOTTOM):
                        self.assertEqual(
                            tile_at(origin_x + offset_x, origin_y + offset_y),
                            mm.TILE_SOLID,
                            f"{region['name']} area {offset_x},{offset_y}",
                        )
                continue
            self.assertNotEqual(tile_at(origin_x, origin_y), mm.TILE_SOLID, f"{region['name']} anchor")
            self.assertEqual(
                tile_at(origin_x, origin_y + mm.FLOOR_OFFSET),
                mm.TILE_SOLID,
                f"{region['name']} floor",
            )
            # Air all the way up from the anchor to the ceiling: a jump has to fit.
            for step in range(1, 8):
                self.assertNotEqual(
                    tile_at(origin_x, origin_y - mm.TILE_SIZE * step),
                    mm.TILE_SOLID,
                    f"{region['name']} column {step} above the anchor",
                )

    def test_wall_top_is_the_tile_ceiling(self) -> None:
        mm = self.mm
        for region in mm.REGIONS:
            self.assertEqual(region["origin"][1] + mm.WALL_TOP, mm.ROOM_TOP, region["name"])

    def test_generated_map_decompresses_to_the_same_tiles(self) -> None:
        # The bytes on disk have to be the tiles the checks above reasoned about: a
        # generator that writes a different array than `pack_tiles` describes would
        # pass every geometry test and still ship the broken map.
        mm = self.mm
        blob = mm.build_map()
        mm.check_map(blob)



if __name__ == "__main__":
    unittest.main(verbosity=2)
