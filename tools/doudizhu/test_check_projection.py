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
]

# A log that satisfies the controller and think gate checks. Synthetic.
BASE_LOG = """\
2026-01-01 I doudizhu: controller initialized; seat_count=3
2026-01-01 I doudizhu: resource room enter; client_id=0
2026-01-01 I doudizhu: resource load done; client_id=0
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


def resource_rows(full: bool) -> list[dict[str, str]]:
    """Resource room rows: the LOAD button plus (optionally) the whole 76 entry grid."""
    rows = [row(role="button", slot=5, id=10, cardIndex=1, x=0, y=90, skin="ddz1_button_load")]
    if not full:
        return rows
    manifest = cp.resource_manifest()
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


def lobby_rows() -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["lobby"]
    return [
        row(role="lobby-avatar", id=20, seat=0, relativeSeat=0, x=ox - 150, y=oy - 205, name="A", skin="default"),
        row(role="lobby-avatar", id=21, seat=1, relativeSeat=1, x=ox + 150, y=oy - 205, name="AI B", skin="default"),
        row(role="lobby-avatar", id=22, seat=2, relativeSeat=2, x=ox, y=oy - 250, name="", skin="default"),
        row(role="button", slot=6, id=23, cardIndex=1, x=ox, y=oy + 90, skin="ddz1_button_join"),
        row(role="button", slot=7, id=24, cardIndex=2, x=ox + 96, y=oy + 90, skin="ddz1_button_spectate"),
    ]


def table_rows(seat: int) -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["table"]
    return [
        row(role="avatar", id=30, seat=seat, relativeSeat=0, x=ox, y=oy, name="A", skin="default"),
        row(role="avatar", id=31, seat=(seat + 1) % 3, relativeSeat=1, x=ox + 160, y=oy - 260, name="AI B", skin="default"),
        row(role="avatar", id=32, seat=(seat + 2) % 3, relativeSeat=2, x=ox - 160, y=oy - 260, name="AI C", skin="default"),
        row(role="card-face", id=40, seat=seat, cardIndex=0, x=ox, y=oy + 200, skin="ddz1_3s"),
        row(role="card-back", id=41, seat=(seat + 1) % 3, cardIndex=0, x=ox + 160, y=oy - 200, skin="ddz1_back"),
        row(role="played-card", id=42, seat=seat, cardIndex=0, x=ox, y=oy - 100, skin="ddz1_ks"),
        row(role="hint", id=43, slot=9, x=ox + 300, y=oy + 90, name="SPACE / CLICK", skin="default"),
        row(role="button", id=44, slot=1, cardIndex=0, x=ox, y=oy + 90, skin="ddz1_button_play"),
    ]


def spectator_rows() -> list[dict[str, str]]:
    ox, oy = cp.REGION_ORIGIN["table"]
    return [
        row(role="card-back", id=50, seat=0, cardIndex=0, x=ox, y=oy + 200, skin="ddz1_back"),
        row(role="played-card", id=51, seat=1, cardIndex=0, x=ox, y=oy - 100, skin="ddz1_qh"),
        row(role="button", id=52, slot=1, cardIndex=0, x=ox, y=oy + 90, skin="ddz1_button_leave"),
    ]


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
    def test_manifest_has_76_unique_entries(self) -> None:
        manifest = cp.resource_manifest()
        self.assertEqual(len(manifest), 76)
        self.assertEqual(len(set(manifest)), 76)
        self.assertEqual(manifest[0], "ddz1_3s")
        self.assertEqual(manifest[51], "ddz1_2d")
        self.assertEqual(manifest[52:56], ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_button"])
        self.assertEqual(manifest[56], "ddz1_button_ready")
        self.assertEqual(manifest[-1], "ddz1_button_leave")

    # ---- resource room ----------------------------------------------------
    def test_resource_full_grid_passes(self) -> None:
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=True))
        checker = self.checker()
        checker.check_resource(0)
        self.assertEqual(checker.failures, [])

    def test_resource_wrong_skin_order_fails(self) -> None:
        rows = resource_rows(full=True)
        rows[3]["skin"] = rows[4]["skin"]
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
        self.assertTrue(any("PENDING only" in note for note in checker.notes))

    def test_resource_foreign_button_fails(self) -> None:
        rows = resource_rows(full=True)
        rows.append(row(role="button", slot=6, id=11, cardIndex=1, x=-4096, y=90, skin="ddz1_button_join"))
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
        # Three avatars with no name at all is not an empty chair: the whole name
        # layer would be missing, so this direction is asserted.
        rows = table_rows(0)
        for entry in rows:
            if entry["role"] == "avatar":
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
        rows = spectator_rows()
        rows.append(row(role="card-face", id=60, seat=0, x=4096, y=200, skin="ddz1_3s"))
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("private card face" in message for message in checker.failures))

    def test_spectator_missing_leave_fails(self) -> None:
        rows = [entry for entry in spectator_rows() if entry["skin"] != "ddz1_button_leave"]
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("LEAVE" in message for message in checker.failures))

    def test_spectator_played_card_off_centre_fails(self) -> None:
        rows = spectator_rows()
        rows[1]["y"] = "-40"
        write_dump(self.dir, "projection-spectator-client1", rows)
        checker = self.checker()
        checker.check_spectator(1)
        self.assertTrue(any("played card at y" in message for message in checker.failures))

    # ---- seated table -----------------------------------------------------
    def test_table_each_seat_passes(self) -> None:
        for seat in range(3):
            write_dump(self.dir, f"projection-viewer{seat}-client0", table_rows(seat))
            checker = self.checker()
            checker.check_table(seat, 0)
            self.assertEqual(checker.failures, [], f"seat {seat}")

    def test_table_own_avatar_not_at_table_origin_fails(self) -> None:
        rows = table_rows(0)
        rows[0]["x"] = "0"  # the lobby origin, the classic M1 leftover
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
        rows[3]["seat"] = "2"
        write_dump(self.dir, "projection-viewer0-client0", rows)
        checker = self.checker()
        checker.check_table(0, 0)
        self.assertTrue(any("owned by seat" in message for message in checker.failures))

    # ---- played card slide ------------------------------------------------
    def played_row(self, relative: int, x: float, y: float) -> dict[str, str]:
        ox, oy = cp.REGION_ORIGIN["table"]
        return row(role="played-card", id=42, seat=0, relativeSeat=relative, cardIndex=0, x=ox + x, y=oy + y, skin="ddz1_ks")

    def test_played_card_slide_start_mid_and_end_pass(self) -> None:
        # Owner relative seat 1 sits at (160, -260), the row at (0, -100).
        for progress in (0.0, 0.5, 1.0):
            rows = table_rows(0)
            rows = [entry for entry in rows if entry["role"] != "played-card"]
            rows.append(self.played_row(1, 160.0 * (1.0 - progress), -260.0 + 160.0 * progress))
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
        write_dump(self.dir, "projection-resource-client0", resource_rows(full=True))
        write_dump(self.dir, "projection-lobby-client0", lobby_rows())
        write_dump(self.dir, "projection-viewer0-client0", table_rows(0))
        write_dump(self.dir, "projection-spectator-client1", spectator_rows())
        saved = sys.argv
        sys.argv = ["check_projection.py", "--dir", self.dir]
        try:
            self.assertEqual(cp.main(), 0)
        finally:
            sys.argv = saved


if __name__ == "__main__":
    unittest.main(verbosity=2)
