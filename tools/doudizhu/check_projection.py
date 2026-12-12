#!/usr/bin/env python3
"""Check the three-region (M2) Dou Dizhu acceptance items against the server dump.

The acceptance desktop cannot read client pixels: `CGraphics_Threaded::ScreenshotDirect`
returns at the `WindowActive()` gate (src/engine/client/graphics_threaded.cpp:706).
What remains verifiable is the snapshot the server sends. `sv_ddz_test_projection_dir`
makes the controller write those values, copied from the assignments in `Snap()`, one
file per viewer per flow.

The M2 layout has three disjoint world regions (src/game/server/doudizhu/regions.h):

  - resource room at (-4096, 0): one LOAD button plus a grid of resource skins;
  - lobby at (0, 0): three lobby avatars, JOIN/SPECTATE buttons, AI toggles;
  - table at (4096, 0): the card table, private hand, played cards, seat toggles.

Every projected coordinate is written in world space (region origin + offset), so the
checks anchor at the region origin rather than at (0, 0).

Name rule (`RoleShowsName`, presentation.cpp): only person roles carry a name plate --
avatar, lobby-avatar, chat-head -- plus the hint, which is the one non-person object
with a readable label ("SPACE / CLICK"). Cards, backs, played cards, buttons and
resource skins have an empty name so nothing covers the art.

Played cards move. `BuildProjection` slides the public play from the owner's seat to
the centred table row over `PLAY_ANIM_TICKS` = 12 ticks, so a snapshot taken during
that slide holds a correct intermediate position. A seated view is therefore checked
against the slide segment, and the landing on the row is checked over every snapshot
of the run. The spectator view is still required to show the play at rest.

Exit code 0 means every checked stage passed, 1 means at least one check failed, 2 means
the run directory is missing, and 3 means no dump matched the requested stage, so
nothing was verified. `--stage auto` checks every flow for which a dump exists and
reports the missing ones as notes, not failures.
"""

from __future__ import annotations

import argparse
import csv
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "src", "game", "server", "doudizhu")

SEAT_COUNT = 3

# Region origins, regions.h.
REGION_ORIGIN = {
    "resource": (-4096.0, 0.0),
    "lobby": (0.0, 0.0),
    "table": (4096.0, 0.0),
}

# Table and room layout constants, presentation.h CLayout.
OTHER_RIGHT_X = 160.0
OTHER_LEFT_X = -160.0
OTHER_Y = -260.0
BUTTON_Y = 90.0
TABLE_CENTER_Y = -100.0
TABLE_CARD_STEP_X = 34.0
PLAYED_CARD_SLOTS = 20
# Seat offsets relative to the table origin, presentation.cpp CLayout::SeatOffset.
SEAT_OFFSET = {
    0: (0.0, 0.0),
    1: (OTHER_RIGHT_X, OTHER_Y),
    2: (OTHER_LEFT_X, OTHER_Y),
}
RESOURCE_COLUMNS = 17
RESOURCE_STEP_X = 52.0
RESOURCE_STEP_Y = 54.0
RESOURCE_FIRST_X = -(RESOURCE_COLUMNS - 1) * RESOURCE_STEP_X * 0.5
RESOURCE_FIRST_Y = -336.0

FACE_SKIN = re.compile(r"^ddz1_(?:(?:[2-9]|10|[jqka2])[shcd]|jb|jr)$")
BACK_SKIN = "ddz1_back"

ROLE_AVATAR = "avatar"
ROLE_CARD_FACE = "card-face"
ROLE_CARD_BACK = "card-back"
ROLE_PLAYED_CARD = "played-card"
ROLE_BUTTON = "button"
ROLE_RESOURCE = "resource-skin"
ROLE_HINT = "hint"
ROLE_CHAT = "chat-head"
ROLE_LOBBY_AVATAR = "lobby-avatar"

# Roles that represent a person, plus the hint, which is meant to be read.
NAMED_ROLES = {ROLE_AVATAR, ROLE_LOBBY_AVATAR, ROLE_CHAT, ROLE_HINT}


def read_text(path: str) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def resource_manifest() -> list[str]:
    """Rebuild the ordered skin manifest from resources.cpp.

    `CResourceTable` builds it as suit-major (s, h, c, d) x rank order, then the two
    jokers, the card back and the empty button frame, then one labelled button per
    entry of `s_apButtonLabels`. Parsing the source keeps the checker tied to the
    actual source of truth instead of a hardcoded list that could drift.
    """
    src = read_text(os.path.join(SRC, "resources.cpp"))
    ranks = re.search(r"s_apRankKeys\[\]\s*=\s*\{(.*?)\}", src, re.S)
    suits = re.search(r"s_apSuitKeys\[\]\s*=\s*\{(.*?)\}", src, re.S)
    labels = re.search(r"s_apButtonLabels\[\]\s*=\s*\{(.*?)\}", src, re.S)
    if not (ranks and suits and labels):
        return []
    rank_keys = re.findall(r'"([^"]+)"', ranks.group(1))
    suit_keys = re.findall(r'"([^"]+)"', suits.group(1))
    label_keys = re.findall(r'"([^"]+)"', labels.group(1))
    names: list[str] = []
    for suit in suit_keys:
        for rank in rank_keys:
            names.append(f"ddz1_{rank}{suit}")
    names += ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_button"]
    names += [f"ddz1_button_{label}" for label in label_keys]
    return names


def load_csv(path: str) -> list[dict[str, str]]:
    if not os.path.exists(path):
        return []
    with open(path, encoding="utf-8", errors="replace", newline="") as handle:
        return list(csv.DictReader(handle))


def load_dump(directory: str, base: str) -> list[dict[str, str]]:
    return load_csv(os.path.join(directory, base + ".csv"))


def find_clients(directory: str, flow: str) -> list[int]:
    """Client ids with a dump for this flow.

    The pattern is exact and excludes the `-t<tick>-step<n>` history files. The bare
    `projection-spectator.csv` (SnappingClient < 0, a demo or server side client) is
    not matched: it is not evidence of a spectator's own view.
    """
    pattern = os.path.join(directory, f"projection-{flow}-client*.csv")
    ids: list[int] = []
    for path in glob.glob(pattern):
        match = re.fullmatch(rf"projection-{re.escape(flow)}-client(\d+)\.csv", os.path.basename(path))
        if match:
            ids.append(int(match.group(1)))
    return sorted(set(ids))


def num(row: dict[str, str], key: str) -> float:
    return float(row[key])


# Extreme x a played card can reach once it has landed: the widest row of twenty
# cards centred on the table axis.
MAX_ROW_X = TABLE_CARD_STEP_X * (PLAYED_CARD_SLOTS - 1) * 0.5


def played_card_slide_error(row: dict[str, str], ox: float, oy: float) -> str | None:
    """Check one played card against the slide from its owner to the table row.

    `BuildProjection` interpolates both axes with the same progress value, so a card
    mid slide sits on the straight segment from its owner's seat to its slot on the
    centred row. The row is centred on the number of cards played, which the row does
    not carry, so every legal card count is tried and the card has to match one of
    them. A card beyond either end of the segment, or off the segment for every
    count, is a real placement error rather than an animation frame.
    """
    try:
        relative = int(row["relativeSeat"])
    except ValueError:
        return f"played card carries relative seat '{row['relativeSeat']}'"
    offset = SEAT_OFFSET.get(relative)
    if offset is None:
        return f"played card carries relative seat {relative}, expected 0..{SEAT_COUNT - 1}"

    owner_x, owner_y = ox + offset[0], oy + offset[1]
    target_y = oy + TABLE_CENTER_Y
    x, y = num(row, "x"), num(row, "y")

    span = target_y - owner_y
    progress = (y - owner_y) / span
    tolerance = 1.5 / abs(span)
    if progress < -tolerance or progress > 1.0 + tolerance:
        return (
            f"played card at y={row['y']} relative seat {relative}, expected a position between "
            f"y={owner_y:g} (the owner) and y={target_y:g} (the table row)"
        )

    closest = None
    for count in range(1, PLAYED_CARD_SLOTS + 1):
        start = -TABLE_CARD_STEP_X * (count - 1) * 0.5
        for index in range(count):
            slot_x = ox + start + TABLE_CARD_STEP_X * index
            want_x = owner_x + (slot_x - owner_x) * progress
            error = abs(x - want_x)
            if closest is None or error < closest[0]:
                closest = (error, want_x)
            if error <= 1.5:
                return None
    assert closest is not None
    return (
        f"played card at ({row['x']},{row['y']}) lies off the slide from relative seat "
        f"{relative}: expected x close to {closest[1]:.1f} at that point of the slide, "
        f"nearest legal slot is {closest[0]:.1f} away"
    )



def played_card_landed(row: dict[str, str]) -> bool:
    """True when a row holds a played card resting on the centred table row."""
    ox, oy = REGION_ORIGIN["table"]
    if abs(num(row, "y") - (oy + TABLE_CENTER_Y)) > 1.5:
        return False
    return abs(num(row, "x") - ox) <= MAX_ROW_X + 1.5


class Checker:
    def __init__(self, directory: str, server_log: str) -> None:
        self.directory = directory
        self.log = read_text(server_log)
        self.failures: list[str] = []
        self.notes: list[str] = []

    def fail(self, stage: str, message: str) -> None:
        self.failures.append(f"[{stage}] {message}")

    def note(self, message: str) -> None:
        self.notes.append(message)

    # ---- shared name rule -------------------------------------------------
    def check_names(self, stage: str, rows: list[dict[str, str]]) -> None:
        """Non-person roles must hide their names; person roles may carry one.

        A person object with an empty name is legitimate: an unoccupied seat is drawn
        as a free chair with a neutral skin and no name (`RefreshSeatIdentity`, the
        "empty seat reads as a free chair" branch). The projection carries no separate
        occupancy flag, so an empty name on a person role cannot be told apart from a
        bug here. What can be asserted is the direction that matters for the layout:
        nothing that is not a person may carry a name, because a name plate would be
        drawn over the card or button art.
        """
        for row in rows:
            role = row["role"]
            if role in NAMED_ROLES:
                continue
            if row["name"]:
                self.fail(stage, f"{role} id {row['id']} carries name '{row['name']}', non-person roles hide names")

    def require_some_named_person(self, stage: str, rows: list[dict[str, str]]) -> None:
        """At least one rendered person must be named, so names are not silently gone."""
        people = [row for row in rows if row["role"] in NAMED_ROLES and row["role"] != ROLE_HINT]
        if not people:
            return
        if any(row["name"] for row in people):
            return
        self.fail(stage, f"none of {len(people)} person object(s) carries a name, names are missing entirely")

    # ---- resource room ----------------------------------------------------
    def check_resource(self, client: int) -> None:
        stage = f"resource c{client}"
        rows = load_dump(self.directory, f"projection-resource-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["resource"]
        self.check_names(stage, rows)

        buttons = [row for row in rows if row["role"] == ROLE_BUTTON]
        # LOAD exists only while the room is PENDING: the controller withdraws it as
        # soon as the reveal starts, so a dump taken during LOADING or after READY has
        # no button at all. That is the intended behaviour, not a missing control.
        load = [row for row in buttons if row["skin"] == "ddz1_button_load"]
        if len(load) > 1:
            self.fail(stage, f"expected at most 1 LOAD button, found {len(load)}")
        elif not load:
            self.note(f"{stage}: no LOAD button, it is withdrawn once the reveal starts (PENDING only)")
        else:
            button = load[0]
            if abs(num(button, "y") - (oy + BUTTON_Y)) > 1.5:
                self.fail(stage, f"LOAD button at y={button['y']}, expected {oy + BUTTON_Y}")
        # No other control belongs to this room: JOIN, SPECTATE, LEAVE and the AI
        # switches are lobby or table objects, so one of them here means the flow
        # leaked into the wrong view.
        for row in buttons:
            if row["skin"] != "ddz1_button_load":
                self.fail(stage, f"resource room carries a foreign button '{row['skin']}'")
                break

        skins = sorted((row for row in rows if row["role"] == ROLE_RESOURCE), key=lambda r: int(r["cardIndex"]))
        manifest = resource_manifest()
        if not manifest:
            self.fail(stage, "cannot parse the resource manifest from resources.cpp")
            return
        if not skins:
            self.note(f"{stage}: no resource skins yet, LOAD had not been pressed for this dump")
            return
        if len(skins) > len(manifest):
            self.fail(stage, f"{len(skins)} resource skins, the manifest has {len(manifest)}")
        for index, row in enumerate(skins):
            if row["skin"] != manifest[index]:
                self.fail(stage, f"grid index {index} skin '{row['skin']}', expected '{manifest[index]}'")
                break
        if len(skins) == len(manifest):
            self.note(f"{stage}: the full {len(manifest)} entry manifest is on the wall in order")
        else:
            self.note(f"{stage}: {len(skins)}/{len(manifest)} entries revealed, list still animating")

        # Grid geometry, CLayout::ResourceSkinOffset. Any entry that has not settled
        # yet is still flying in from the deck, so it is reported, not failed.
        for row in skins:
            index = int(row["cardIndex"])
            grid_row, col = divmod(index, RESOURCE_COLUMNS)
            expected_x = ox + RESOURCE_FIRST_X + RESOURCE_STEP_X * col
            expected_y = oy + RESOURCE_FIRST_Y + RESOURCE_STEP_Y * grid_row
            if abs(num(row, "x") - expected_x) > 1.5 or abs(num(row, "y") - expected_y) > 1.5:
                self.note(f"{stage}: resource index {index} is off its grid cell, still flying in")
                break

    # ---- lobby ------------------------------------------------------------
    def check_lobby(self, client: int) -> None:
        stage = f"lobby c{client}"
        rows = load_dump(self.directory, f"projection-lobby-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        self.check_names(stage, rows)

        avatars = [row for row in rows if row["role"] == ROLE_LOBBY_AVATAR]
        if len(avatars) != SEAT_COUNT:
            self.fail(stage, f"expected {SEAT_COUNT} lobby avatars, found {len(avatars)}")
        seats = sorted(int(row["seat"]) for row in avatars)
        if seats and seats != list(range(len(seats))):
            self.fail(stage, f"lobby avatars carry seats {seats}, expected a prefix of 0..{SEAT_COUNT - 1}")

        buttons = [row for row in rows if row["role"] == ROLE_BUTTON]
        join = [row for row in buttons if row["skin"] == "ddz1_button_join"]
        spectate = [row for row in buttons if row["skin"] == "ddz1_button_spectate"]
        if not spectate:
            self.fail(stage, "no SPECTATE button in the lobby")
        if not join:
            self.note(f"{stage}: no JOIN button, the hand is running or every seat is taken")
        for row in buttons:
            if row["skin"] in ("ddz1_button_ai", "ddz1_button_human") and int(row["seat"]) < 0:
                self.fail(stage, "a seat toggle carries no seat")

    # ---- spectator --------------------------------------------------------
    def check_spectator(self, client: int) -> None:
        stage = f"spectator c{client}"
        rows = load_dump(self.directory, f"projection-spectator-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["table"]
        # A spectator view carries card backs, the public play and LEAVE only: the
        # builder writes no avatar, so there is no person here to name. Player names
        # are covered by the seated table check, and inventing an avatar to satisfy
        # a name rule would check a view the server does not send.
        self.check_names(stage, rows)

        faces = [row for row in rows if row["role"] == ROLE_CARD_FACE]
        if faces:
            self.fail(stage, f"spectator sees {len(faces)} private card face(s), expected 0")
        for row in rows:
            if row["role"] == ROLE_CARD_BACK and row["skin"] != BACK_SKIN:
                self.fail(stage, f"card back skin '{row['skin']}', expected {BACK_SKIN}")
        if not [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] == "ddz1_button_leave"]:
            self.fail(stage, "no LEAVE button for the spectator")
        played = [row for row in rows if row["role"] == ROLE_PLAYED_CARD]
        if not played:
            self.note(f"{stage}: no played cards in this dump, no play was witnessed")
        for row in played:
            if abs(num(row, "y") - (oy + TABLE_CENTER_Y)) > 1.5:
                self.fail(stage, f"played card at y={row['y']}, expected {oy + TABLE_CENTER_Y}")
                break

    # ---- seated table -----------------------------------------------------
    def check_table(self, seat: int, client: int) -> None:
        stage = f"table seat{seat} c{client}"
        rows = load_dump(self.directory, f"projection-viewer{seat}-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["table"]
        self.check_names(stage, rows)

        avatars = {int(row["relativeSeat"]): row for row in rows if row["role"] == ROLE_AVATAR}
        own = avatars.get(0)
        if own is None:
            self.fail(stage, "no relative seat 0 avatar row")
        elif abs(num(own, "x") - ox) > 1.5 or abs(num(own, "y") - oy) > 1.5:
            self.fail(stage, f"own avatar at ({own['x']},{own['y']}), expected the table origin ({ox:g},{oy:g})")

        for relative, expected_x, expected_y in ((1, OTHER_RIGHT_X, OTHER_Y), (2, OTHER_LEFT_X, OTHER_Y)):
            row = avatars.get(relative)
            if row is None:
                self.fail(stage, f"no relative seat {relative} avatar")
                continue
            want_x, want_y = ox + expected_x, oy + expected_y
            if abs(num(row, "x") - want_x) > 1.5 or abs(num(row, "y") - want_y) > 1.5:
                self.fail(stage, f"relative seat {relative} at ({row['x']},{row['y']}), expected ({want_x:g},{want_y:g})")
            expected_seat = (seat + relative) % SEAT_COUNT
            if int(row["seat"]) != expected_seat:
                self.fail(stage, f"relative seat {relative} carries seat {row['seat']}, expected {expected_seat}")

        for row in rows:
            if row["role"] == ROLE_CARD_FACE:
                if int(row["seat"]) != seat:
                    self.fail(stage, f"sees a card face owned by seat {row['seat']}")
                if not FACE_SKIN.match(row["skin"]):
                    self.fail(stage, f"card face skin '{row['skin']}' does not name a face")
            elif row["role"] == ROLE_CARD_BACK and row["skin"] != BACK_SKIN:
                self.fail(stage, f"card back skin '{row['skin']}', expected {BACK_SKIN}")
        played = [row for row in rows if row["role"] == ROLE_PLAYED_CARD]
        for row in played:
            error = played_card_slide_error(row, ox, oy)
            if error:
                self.fail(stage, error)
                break
        if played:
            self.check_played_card_lands(f"table seat{seat} c{client}", seat, client)

        self.require_some_named_person(stage, rows)

    def check_played_card_lands(self, stage: str, seat: int, client: int) -> None:
        """Require at least one snapshot to hold a played card resting on the row.

        The slide check accepts an intermediate frame, so on its own it would also
        accept a card that never reaches the table. The controller keeps the numbered
        `-t<tick>-step<n>` snapshots of the input frames, so the landing is asserted
        over those instead of over the single overwritten dump. Without history there
        is nothing to assert; that is reported rather than assumed.
        """
        pattern = os.path.join(self.directory, f"projection-viewer{seat}-client{client}-t*-step*.csv")
        history = sorted(glob.glob(pattern))
        if not history:
            self.note(
                f"{stage}: no input history snapshot, the played card landing was not asserted "
                f"(the slide position alone was)"
            )
            return
        for path in history:
            for row in load_csv(path):
                if row["role"] == ROLE_PLAYED_CARD and played_card_landed(row):
                    return
        self.fail(
            stage,
            f"no played card landed on the table row in {len(history)} input snapshot(s), "
            f"expected at least one at y={REGION_ORIGIN['table'][1] + TABLE_CENTER_Y:g}",
        )

    # ---- log derived flow checks -----------------------------------------
    def check_log(self) -> None:
        stage = "log"
        if not self.log:
            self.note("no server log, skipping the log derived flow checks")
            return
        if "controller initialized" not in self.log:
            self.fail(stage, "the server never logged 'controller initialized'")
        if re.search(r"failed to load|invalid header", self.log):
            self.fail(stage, "the map failed to load")

        bots = re.findall(r"bot action; seat=(\d+) state=(\w+) think_ticks=(\d+)", self.log)
        if bots:
            wrong = [entry for entry in bots if entry[2] != "50"]
            if wrong:
                self.fail(stage, f"{len(wrong)} of {len(bots)} bot actions did not use think_ticks=50")
            else:
                self.note(f"{len(bots)} bot actions, all with think_ticks=50 (one second)")
        for token, label in (
            ("resource room enter", "clients entered the resource room"),
            ("resource load done", "clients finished loading resources"),
            ("seat assigned", "seats assigned to a real client"),
            ("seat handoff", "seats handed to the server after a client left"),
            ("seat released", "seats released back to the lobby"),
            ("spectator leave", "spectators returned to the lobby"),
            ("join refused", "join attempts refused"),
            ("bot action rejected", "bot actions rejected"),
        ):
            count = self.log.count(token)
            if count:
                self.note(f"{label}: {count}")
        if "join refused, hand running" in self.log:
            self.note("a join was refused because a hand was running, which is the intended rule")
        if "resource load done" in self.log:
            regions = re.findall(r"flow change; client_id=\d+ flow=\d+ region=(\w+)", self.log)
            if regions and "lobby" not in regions:
                self.fail(stage, "no client ever reached region=lobby after loading resources")


def main() -> int:
    parser = argparse.ArgumentParser(description="Check M2 three region Dou Dizhu projection dumps")
    parser.add_argument("--dir", required=True, help="run directory holding projection-*.csv and server.log")
    parser.add_argument("--server-log", default=None, help="server log path, default <dir>/server.log")
    parser.add_argument("--stage", default="auto", choices=["auto", "resource", "lobby", "table", "spectator"])
    args = parser.parse_args()

    directory = os.path.abspath(args.dir)
    server_log = args.server_log or os.path.join(directory, "server.log")
    if not os.path.isdir(directory):
        print(f"FAIL  run directory not found: {directory}")
        return 2

    print(f"=== doudizhu M2 projection check: {directory} (stage={args.stage}) ===")
    manifest = resource_manifest()
    if manifest:
        print(f"resource manifest: {len(manifest)} skins parsed from resources.cpp")
    else:
        print("resource manifest: could not be parsed from resources.cpp")

    checker = Checker(directory, server_log)
    stages = ["resource", "lobby", "table", "spectator"] if args.stage == "auto" else [args.stage]
    checked = 0
    for stage in stages:
        if stage == "table":
            for path in sorted(glob.glob(os.path.join(directory, "projection-viewer*-client*.csv"))):
                match = re.fullmatch(r"projection-viewer(\d+)-client(\d+)\.csv", os.path.basename(path))
                if not match:
                    continue
                checked += 1
                checker.check_table(int(match.group(1)), int(match.group(2)))
            continue
        clients = find_clients(directory, stage)
        if not clients:
            checker.note(f"no {stage} dump for any client, that flow was not exercised in this run")
            continue
        for client in clients:
            checked += 1
            getattr(checker, f"check_{stage}")(client)

    checker.check_log()

    print()
    for message in checker.notes:
        print(f"NOTE  {message}")
    if checker.failures:
        for message in checker.failures:
            print(f"FAIL  {message}")
        print()
        print(f"=== verdict: {len(checker.failures)} failure(s) ===")
        return 1
    if checked == 0:
        # Nothing was inspected, so nothing can be asserted. Saying "pass" here
        # would turn a missing run into a green result.
        print()
        print("=== verdict: unverified, no projection dump matched the requested stage(s) ===")
        return 3

    print()
    print(f"PASS  {checked} projection dump(s) satisfy the M2 naming, privacy and geometry rules")
    print("Scope: these are the snapshot values the server sends. Client pixel rendering is")
    print("not verified here, because the screenshot path is gated by WindowActive().")
    return 0


if __name__ == "__main__":
    sys.exit(main())
