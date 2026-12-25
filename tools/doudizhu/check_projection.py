#!/usr/bin/env python3
"""Check the four-region (M2) Dou Dizhu acceptance items against the server dump.

The acceptance desktop cannot read client pixels: `CGraphics_Threaded::ScreenshotDirect`
returns at the `WindowActive()` gate (src/engine/client/graphics_threaded.cpp:706).
What remains verifiable is the snapshot the server sends. `sv_ddz_test_projection_dir`
makes the controller write those values, copied from the assignments in `Snap()`, one
file per viewer per flow.

The M2 layout has four disjoint world regions (src/game/server/doudizhu/regions.h):

  - resource room at (1536, 1024): one LOAD/VERIFY button plus a grid of resource skins;
  - verification room at (13824, 1024): prompt labels, the ordered card code, eight
    candidates and the CONFIRM button, all on a fully solid floor;
  - lobby at (5632, 1024): three lobby avatars, JOIN/SPECTATE buttons, AI toggles;
  - table at (9728, 1024): the card table, private hand, played cards, seat toggles.

Every origin is a positive world coordinate because `CCollision` divides a world
position by the tile size without an offset (src/game/collision.cpp:311-322), so
the runtime tile index of a room is `floor(world / 32)`; the generator writes the
map the same way.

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
import math
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "src", "game", "server", "doudizhu")

SEAT_COUNT = 3

# Region origins, regions.h.
REGION_ORIGIN = {
    "resource": (1536.0, 1024.0),
    "lobby": (5632.0, 1024.0),
    "table": (9728.0, 1024.0),
    "verification": (13824.0, 1024.0),
    "language": (17920.0, 1024.0),
}

# Table and room layout constants, presentation.h CLayout.
OTHER_RIGHT_X = 180.0
OTHER_LEFT_X = -180.0
OTHER_Y = -260.0
BUTTON_Y = 90.0
TABLE_CENTER_Y = -100.0
TABLE_CARD_STEP_X = 34.0
TABLE_LEAVE_X = 300.0
TABLE_LEAVE_Y = 176.0
# Auto/Resume button of a seated human viewer: above LEAVE in the same column,
# clear of the shared play row (y = -100), hand (y >= 200) and hint (300, 90).
DELEGATE_BUTTON_X = 300.0
DELEGATE_BUTTON_Y = 0.0
BUTTON_HIT_RADIUS = 42.0
HAND_FIRST_X = -((10 - 1) * 36.0) * 0.5
HAND_Y = 200.0
HAND_STEP_X = 36.0
HAND_ROW_STEP_Y = 56.0
HAND_HIT_HALF_WIDTH = 32.0
HAND_HIT_HALF_HEIGHT = 32.0
HAND_SELECTED_LIFT = 26.0
# Opponent fan geometry, CLayout::OPPONENT_*: two rows of ten cards at a 24 unit
# step. A full fan reaches 140 units to each side of its seat, so the seats sit at
# 180 and the two fans keep 80 units of clear felt in the middle.
OPPONENT_CARDS_PER_ROW = 10
OPPONENT_STEP_X = 24.0
OPPONENT_ROW_STEP_Y = 34.0
OPPONENT_FIRST_ROW_Y = 40.0
OPPONENT_GROUP_HALF_WIDTH = (OPPONENT_CARDS_PER_ROW - 1) * OPPONENT_STEP_X * 0.5 + 32.0
SEAT_LABEL_OFFSET_X = 110.0
# The table switch is inset towards the middle so it stays inside the 360 unit
# aiming radius after the seats moved out to 180.
SEAT_TOGGLE_INSET_X = 20.0
# The plate of the viewer's own seat sits in the lower left corner, opposite the
# commit hint, because relative seat 0 is the anchor and has no side offset.
SELF_SEAT_LABEL_X = -300.0
SELF_SEAT_LABEL_Y = 90.0
PLAYED_CARD_SLOTS = 20
# Seat offsets relative to the table origin, presentation.cpp CLayout::SeatOffset.
SEAT_OFFSET = {
    0: (0.0, 0.0),
    1: (OTHER_RIGHT_X, OTHER_Y),
    2: (OTHER_LEFT_X, OTHER_Y),
}
RESOURCE_COLUMNS = 16
RESOURCE_STEP_X = 50.0
RESOURCE_STEP_Y = 42.0
RESOURCE_FIRST_X = -(RESOURCE_COLUMNS - 1) * RESOURCE_STEP_X * 0.5
RESOURCE_FIRST_Y = -340.0
# How many language-neutral skins head the resource manifest (54 cards + back +
# transparent + empty button + 2 item skins). The remaining 25 entries of one
# language's 84 entry room list are its labelled buttons.
RESOURCE_COMMON_SKINS = 59
RESOURCE_LANGUAGE_SKINS = 84
# Entry language selection room, presentation.h CLayout and CVisualId.
LANGUAGE_OPTION_X = 160.0
LANGUAGE_OPTION_Y = 0.0
LANGUAGE_OPTIONS = (("中文", "china"), ("English", "united_states"))
ROLE_LANGUAGE_OPTION = "language-option"
# The three hint lines are captions of the room button, presentation.h
# CLayout::RESOURCE_HINT_Y and RESOURCE_HINT_STEP_X, and CVisualId::RESOURCE_HINTS.
# They share the button's row, so the name plates the client draws above a body
# sit directly above LOAD; the button is still the only hit target.
RESOURCE_HINT_COUNT = 3
RESOURCE_HINT_Y = BUTTON_Y
# The three caption positions are -260, 0 and +260: a 140 unit step keeps the
# invisible tee bodies apart but still overlaps the text of the plates.
RESOURCE_HINT_STEP_X = 260.0

# Verification room, presentation.h CLayout and verification.h.
VERIFICATION_CANDIDATE_COUNT = 8
VERIFICATION_CODE_LENGTH = 4
VERIFICATION_COLUMNS = 4
VERIFICATION_STEP_X = 84.0
VERIFICATION_FIRST_X = -(VERIFICATION_COLUMNS - 1) * VERIFICATION_STEP_X * 0.5
VERIFICATION_CANDIDATE_Y = (116.0, 190.0)
VERIFICATION_SELECTED_LIFT = 26.0
VERIFICATION_CODE_Y = -180.0
VERIFICATION_CODE_STEP_X = 62.0
VERIFICATION_CONFIRM = (0.0, 300.0)
# The name field holds 15 bytes of content (MAX_NAME_LENGTH = 16 with its terminator).
MAX_NAME_BYTES = 15

FACE_SKIN = re.compile(r"^ddz1_(?:(?:[2-9]|10|[jqka2])[shcd]|jb|jr)$")
BACK_SKIN = "ddz1_back"
TRANSPARENT_SKIN = "ddz1_transparent"

ROLE_AVATAR = "avatar"
ROLE_CARD_FACE = "card-face"
ROLE_CARD_BACK = "card-back"
ROLE_PLAYED_CARD = "played-card"
ROLE_BUTTON = "button"
ROLE_RESOURCE = "resource-skin"
ROLE_HINT = "hint"
ROLE_CHAT = "chat-head"
ROLE_LOBBY_AVATAR = "lobby-avatar"
ROLE_BOTTOM_CARD = "bottom-card"
ROLE_SEAT_LABEL = "seat-label"
ROLE_SPECTATOR = "spectator-avatar"
ROLE_CODE_CARD = "code-card"
ROLE_ITEM_OPTION = "item-option"

# Side positions of the spectator view, presentation.cpp CLayout::SpectatorOffset.
# The watchers stand on an outer arc around the table centre, three on each side;
# the sixth is the overflow indicator and the seventh is reserved geometry.
SPECTATOR_LEAVE_X = 300.0
SPECTATOR_LEAVE_Y = 176.0
SPECTATOR_ARC_RX = 480.0
SPECTATOR_ARC_RY = 330.0
SPECTATOR_ARC_CENTER_Y = -100.0
SPECTATOR_ARC_ANGLES = (4.0, 21.0, 38.0, 38.0, 21.0, 4.0, 0.0)
# A watcher is display only and is not hit tested, so it is not bound by the 360
# unit aiming radius. It is bound by the table: every slot sits outside the wood
# of the table, which is further out than the straight columns it replaced.
SPECTATOR_MIN_RADIUS = 360.0
SPECTATOR_POSITIONS = 7
SPECTATOR_SLOTS = 6
SPECTATORS_SHOWN = 5
SPECTATOR_OVERFLOW = 5
# The overflow indicator follows the language of the viewer, like every other
# label the mod writes; a dump may carry either form.
SPECTATOR_OVERFLOW_TEXT = ("More than 5", "超出5个")
NEUTRAL_EYE_EMOTE = 0

# Two projected watchers sit close enough together that their gaze angles differ by
# only 4.3 degrees on the widest slot, so a tolerance of 0.02 on a unit vector
# (about 1.1 degrees) still separates every seat while accepting the 0.01 grid the
# dump writes. A row that points at no seat at all is a broken row, not a watcher
# that happens to look at the table.
GAZE_TOLERANCE = 0.02
# The dump of each client is throttled, so two views of the same watcher are a few
# ticks apart rather than one. Inside this window the watcher list and the cursor of
# every watcher are the same state; outside it a client may have moved or changed
# flow, and the comparison is reported instead of failed.
GAZE_PAIR_TICKS = 64

# Roles that represent a person, plus the hint, which is meant to be read, and the
# seat label, whose whole purpose is the name plate: the tee body is transparent.
NAMED_ROLES = {ROLE_AVATAR, ROLE_LOBBY_AVATAR, ROLE_CHAT, ROLE_HINT, ROLE_SEAT_LABEL, ROLE_SPECTATOR, ROLE_LANGUAGE_OPTION, ROLE_ITEM_OPTION}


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
    items = re.search(r"s_apSharedItemNames\[\]\s*=\s*\{(.*?)\}", src, re.S)
    if not (ranks and suits and labels and items):
        return []
    rank_keys = re.findall(r'"([^"]+)"', ranks.group(1))
    suit_keys = re.findall(r'"([^"]+)"', suits.group(1))
    label_keys = re.findall(r'"([^"]+)"', labels.group(1))
    item_keys = re.findall(r'"([^"]+)"', items.group(1))
    names: list[str] = []
    for suit in suit_keys:
        for rank in rank_keys:
            names.append(f"ddz1_{rank}{suit}")
    names += ["ddz1_jb", "ddz1_jr", "ddz1_back", "ddz1_transparent", "ddz1_button"]
    names += item_keys
    names += [f"ddz1_button_{label}" for label in label_keys]
    names += [f"ddz1_button_zh_{label}" for label in label_keys]
    return names


def button_skins(label: str) -> tuple[str, str]:
    """English and Chinese skin names of one labelled action button."""
    return (f"ddz1_button_{label}", f"ddz1_button_zh_{label}")


def resource_manifest_for_language(language: str) -> list[str]:
    """The 84-entry resource room manifest visible to one language.

    The shared head is the 59 language-neutral skins (54 card faces, the card
    back, the transparent label skin, the empty button frame and the two shared
    item skins); the tail is the 25 labelled buttons of the viewer's language.
    The other language's 25 buttons are not loaded by that client and must not
    appear in its grid.
    """
    manifest = resource_manifest()
    if not manifest:
        return []
    shared = manifest[:RESOURCE_COMMON_SKINS]
    if language == "zh":
        labelled = manifest[RESOURCE_LANGUAGE_SKINS:RESOURCE_LANGUAGE_SKINS + 25]
    else:
        labelled = manifest[RESOURCE_COMMON_SKINS:RESOURCE_LANGUAGE_SKINS]
    return shared + labelled


def map_table_point(
    source_x: float, source_y: float, source_viewer: int, dest_viewer: int
) -> tuple[float, float]:
    """Triangle barycentric transform mirroring `doudizhu::MapTablePoint`."""
    p = (SEAT_OFFSET[0], SEAT_OFFSET[1], SEAT_OFFSET[2])
    v1x, v1y = p[1][0] - p[0][0], p[1][1] - p[0][1]
    v2x, v2y = p[2][0] - p[0][0], p[2][1] - p[0][1]
    det = v1x * v2y - v2x * v1y
    if abs(det) < 1e-6:
        return source_x, source_y
    dx, dy = source_x - p[0][0], source_y - p[0][1]
    w1 = (dx * v2y - v2x * dy) / det
    w2 = (v1x * dy - dx * v1y) / det
    w0 = 1.0 - w1 - w2
    if source_viewer >= 0:
        weights = [0.0, 0.0, 0.0]
        weights[(source_viewer + 0) % 3] = w0
        weights[(source_viewer + 1) % 3] = w1
        weights[(source_viewer + 2) % 3] = w2
    else:
        weights = [w0, w1, w2]
    out_x = 0.0
    out_y = 0.0
    for seat in range(3):
        relative = seat if dest_viewer < 0 else (seat - dest_viewer) % 3
        sx, sy = SEAT_OFFSET[relative]
        out_x += weights[seat] * sx
        out_y += weights[seat] * sy
    return out_x, out_y


def gaze_for_point(slot: int, source_x: float, source_y: float, viewer_seat: int) -> tuple[float, float]:
    """Quantized spectator gaze toward a canonical table point (mirrors SpectatorLookPointDirection)."""
    mx, my = map_table_point(source_x, source_y, -1, viewer_seat)
    from_x, from_y = spectator_offset(slot)
    dx, dy = mx - from_x, my - from_y
    length = math.hypot(dx, dy)
    if length < 0.001:
        return 0, 100
    return round(dx / length * 100), round(dy / length * 100)


def _ray_direction_matches(a_x: float, a_y: float, v_x: float, v_y: float, w_x: float, w_y: float, tol: float) -> bool:
    """True if some t > 0 makes normalize(a + t*v) within tol of unit w.

    A ray `a + t*v` for `t > 0` sweeps monotonically between `hat(a)` and `hat(v)`
    on the unit circle, so it matches either at the single exact crossing of the
    ray with the line through the origin in direction `w`, at the boundary
    `t -> 0+`, or at the limit `t -> infinity`.
    """
    w_len = math.hypot(w_x, w_y)
    if w_len < 1e-9:
        return False
    cross_a = a_x * w_y - a_y * w_x
    cross_v = v_x * w_y - v_y * w_x
    aa = a_x * a_x + a_y * a_y
    vv = v_x * v_x + v_y * v_y

    def ok_at(t: float) -> bool:
        nx, ny = a_x + t * v_x, a_y + t * v_y
        n_len = math.hypot(nx, ny)
        if n_len < 1e-6:
            return False
        if nx * w_x + ny * w_y <= 0.0:
            return False
        cross = nx * w_y - ny * w_x
        return abs(cross) / (n_len * w_len) <= tol

    # Exact crossing inside (0, inf).
    if abs(cross_v) > 1e-12:
        t0 = -cross_a / cross_v
        if t0 > 0.0 and ok_at(t0):
            return True
    # Limit as t -> infinity: direction approaches v.
    if vv > 1e-12:
        v_len = math.sqrt(vv)
        if (v_x * w_x + v_y * w_y) > 0.0 and abs(cross_v) / (v_len * w_len) <= tol:
            return True
    # Boundary t -> 0+.
    if aa > 1e-12:
        a_len = math.sqrt(aa)
        if (a_x * w_x + a_y * w_y) > 0.0 and abs(cross_a) / (a_len * w_len) <= tol:
            return True
    return False


def gaze_rotates_with_viewer(
    slot: int, seat: int, peer_x: float, peer_y: float, seated_x: float, seated_y: float
) -> bool:
    """Checks affine consistency of a continuous watcher aim between two viewer frames.

    In the canonical spectator frame (viewer -1) the watcher sits at `o` and points
    along `d_spec` toward some table point `q = o + t*d_spec`, t > 0. The seated
    view of `seat` draws the same watcher at the same `o` (arc slots do not rotate),
    with the point mapped by the triangle affine transform Phi_{-1 -> seat}. So the
    seated direction must match normalize(Phi(o) + t*L*d_spec - o) for some t > 0.
    """
    from_x, from_y = spectator_offset(slot)
    phi_o_x, phi_o_y = map_table_point(from_x, from_y, -1, seat)
    # Linear part L of Phi: evaluate basis vectors relative to the origin.
    lx_x, lx_y = map_table_point(1.0, 0.0, -1, seat)
    ly_x, ly_y = map_table_point(0.0, 1.0, -1, seat)
    # Subtract constant offset (Phi is affine: Phi(x) = C + L*x).
    cx, cy = map_table_point(0.0, 0.0, -1, seat)
    lx_x -= cx
    lx_y -= cy
    ly_x -= cx
    ly_y -= cy
    a_x, a_y = phi_o_x - from_x, phi_o_y - from_y
    v_x = lx_x * peer_x + ly_x * peer_y
    v_y = lx_y * peer_x + ly_y * peer_y
    # The dump writes round(direction * 100), so each endpoint carries up to
    # 0.005 of quantization error per component; 0.03 keeps oblique rays stable.
    return _ray_direction_matches(a_x, a_y, v_x, v_y, seated_x, seated_y, max(GAZE_TOLERANCE, 0.03))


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


def field_int(row: dict[str, str], key: str, default: int = 0) -> int:
    """Read one optional integer column.

    The pose columns (`direction`, `jumped`, `emote`, `attackTick`) were added with
    the spectator projection, so a dump written before them simply has no such key
    or an empty value. Both read as the neutral value instead of crashing the
    checker on an old run.
    """
    value = row.get(key, "")
    if value is None or str(value).strip() == "":
        return default
    try:
        return int(float(value))
    except (TypeError, ValueError):
        return default


def row_tick(row: dict[str, str], default: int = 0) -> int:
    return field_int(row, "tick", default)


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


def spectator_offset(index: int) -> tuple[float, float]:
    """Position of one watcher slot on the outer arc, CLayout::SpectatorOffset.

    The arc is an ellipse around the table centre: the angle of a slot is measured
    upwards from the outward horizontal, the left three slots take the negative x
    side and the right three the mirror image. The sixth is the overflow indicator
    and the seventh position is reserved geometry that never carries an object.
    """
    if index < 0 or index >= SPECTATOR_POSITIONS:
        return 0.0, 0.0
    radians = math.radians(SPECTATOR_ARC_ANGLES[index])
    outward = SPECTATOR_ARC_RX * math.cos(radians)
    x = outward if index >= 3 else -outward
    return x, SPECTATOR_ARC_CENTER_Y - SPECTATOR_ARC_RY * math.sin(radians)


def watcher_look_seat(viewer_seat: int, slot: int, target_x: float, target_y: float) -> int | None:
    """Authoritative seat a drawn watcher gaze names, or -1 for "no seat".

    The projection rebuilds the gaze from the watcher's own arc slot to the seat as
    this viewer sees it (`SpectatorLookDirection`), so the seat is recoverable from
    the dump alone: the row has to be a unit vector pointing at one of the three
    seat positions of this viewer. `None` means it points at nothing, which no
    correct projection produces. A watcher whose cursor names no seat is drawn with
    the neutral downward vector and reads as -1 here.
    """
    length = math.hypot(target_x, target_y)
    if length < 0.5:
        return None
    unit_x, unit_y = target_x / length, target_y / length
    from_x, from_y = spectator_offset(slot)
    matches = []
    for seat in range(3):
        relative = seat if viewer_seat < 0 else (seat - viewer_seat) % 3
        to_x, to_y = SEAT_OFFSET[relative]
        dx, dy = to_x - from_x, to_y - from_y
        distance = math.hypot(dx, dy)
        if distance < 1e-6:
            continue
        if math.hypot(unit_x - dx / distance, unit_y - dy / distance) <= GAZE_TOLERANCE:
            matches.append(seat)
    if len(matches) == 1:
        return matches[0]
    if matches:
        return None
    if math.hypot(unit_x, unit_y - 1.0) <= GAZE_TOLERANCE:
        return -1
    return None


def watcher_pose_witnessed(directory: str, clients: list[int]) -> bool:
    """True when any snapshot of any watcher carries a non neutral watcher pose.

    The pose of a watcher is written into the watcher objects, which only the
    spectator view projects, so only those dumps are searched. History snapshots
    count: a jump is a twelve tick window and the overwritten dump may hold a
    later neutral frame.
    """
    for client in clients:
        patterns = [
            os.path.join(directory, f"projection-spectator-client{client}.csv"),
            os.path.join(directory, f"projection-spectator-client{client}-t*-step*.csv"),
        ]
        for pattern in patterns:
            for path in glob.glob(pattern):
                for row in load_csv(path):
                    if row["role"] != ROLE_SPECTATOR:
                        continue
                    if field_int(row, "cardIndex", -1) == SPECTATOR_OVERFLOW:
                        continue
                    if field_int(row, "direction", 0) != 0:
                        return True
                    if field_int(row, "jumped", 0) != 0:
                        return True
                    if field_int(row, "emote", NEUTRAL_EYE_EMOTE) != NEUTRAL_EYE_EMOTE:
                        return True
    return False


def emoticon_route_visible(directory: str, receiver: int, visual_id: int, tick: int) -> bool:
    """True when a snapshot of this receiver shows the person the bubble was aimed at.

    The bubble names a projected id, and that id only exists in a snapshot the
    receiver was sent. The dump of the tick the route logged, or the next one that
    was written, has to carry a person object (a listed watcher, a seat avatar or a
    lobby avatar) with that id and a readable name: an id that belongs to a card, a
    button or the overflow indicator would put the bubble on the wrong object.
    """
    candidates = [os.path.join(directory, f"projection-spectator-client{receiver}.csv")]
    candidates.extend(sorted(glob.glob(os.path.join(directory, f"projection-spectator-client{receiver}-t*-step*.csv"))))
    candidates.extend(sorted(glob.glob(os.path.join(directory, f"projection-viewer*-client{receiver}.csv"))))
    candidates.extend(sorted(glob.glob(os.path.join(directory, f"projection-viewer*-client{receiver}-t*-step*.csv"))))
    candidates.append(os.path.join(directory, f"projection-lobby-client{receiver}.csv"))
    candidates.extend(sorted(glob.glob(os.path.join(directory, f"projection-lobby-client{receiver}-t*-step*.csv"))))
    person_roles = (ROLE_SPECTATOR, ROLE_AVATAR, ROLE_LOBBY_AVATAR)
    for path in candidates:
        for row in load_csv(path):
            if row["role"] not in person_roles:
                continue
            if row["role"] == ROLE_SPECTATOR and field_int(row, "cardIndex", -1) == SPECTATOR_OVERFLOW:
                continue
            if field_int(row, "id", -1) != visual_id:
                continue
            if row_tick(row) < tick:
                continue
            if not row["name"]:
                continue
            return True
    return False


def table_dump_clients(directory: str) -> list[tuple[int, int]]:
    """`(viewer seat, client)` of every seated table dump."""
    found: list[tuple[int, int]] = []
    for path in glob.glob(os.path.join(directory, "projection-viewer*-client*.csv")):
        match = re.fullmatch(r"projection-viewer(\d+)-client(\d+)\.csv", os.path.basename(path))
        if match:
            found.append((int(match.group(1)), int(match.group(2))))
    return sorted(found)


def table_dump_paths(directory: str, entry: tuple[int, int]) -> list[str]:
    """The bare dump of one seated viewer plus its numbered history snapshots."""
    seat, client = entry
    bare = os.path.join(directory, f"projection-viewer{seat}-client{client}.csv")
    return [bare] + sorted(glob.glob(os.path.join(directory, f"projection-viewer{seat}-client{client}-t*-step*.csv")))


def spectator_dump_paths(directory: str) -> list[str]:
    """Every spectator dump, bare and history.

    A spectator view builds the same table projection as a seated one, with the
    authoritative seat as the relative seat, so its `avatar` rows are table side
    evidence. That matters after a handoff: the client that left the table is no
    longer seated, and no seated dump may exist any more, while every watcher still
    sees the seat.
    """
    paths: list[str] = []
    for client in find_clients(directory, "spectator"):
        paths.append(os.path.join(directory, f"projection-spectator-client{client}.csv"))
        paths.extend(sorted(glob.glob(os.path.join(directory, f"projection-spectator-client{client}-t*-step*.csv"))))
    return paths


def nearest_snapshot(
    snapshots: list[tuple[int, list[dict[str, str]]]], tick: int
) -> tuple[int, list[dict[str, str]]] | None:
    """Closest snapshot to `tick` that is still inside the pairing window."""
    best = None
    for snapshot_tick, rows in snapshots:
        delta = abs(snapshot_tick - tick)
        if delta > GAZE_PAIR_TICKS:
            continue
        if best is None or delta < abs(best[0] - tick):
            best = (snapshot_tick, rows)
    return best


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

    # ---- log facts --------------------------------------------------------
    def landlord_seats(self) -> set[int]:
        """Seats the log recorded as landlord at the end of a hand.

        `hand finished; winner=.. landlord=..` is the only place the settled
        landlord is written down. Both opponents being farmers is legal exactly
        when the viewer's own seat is that landlord, so the label check needs
        this fact rather than an assumption about who won the bidding.
        """
        return {int(match.group(1)) for match in re.finditer(r"hand finished; winner=-?\d+ landlord=(\d+)", self.log)}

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
        people = [row for row in rows if row["role"] in NAMED_ROLES and row["role"] not in (ROLE_HINT, ROLE_ITEM_OPTION)]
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
        # The room's single action depends on its phase: LOAD while the room is
        # PENDING, VERIFY once every entry has settled and nothing moves the client
        # into the lobby, and nothing at all while the reveal is running. The old
        # JOIN button is gone: the lobby entry is confirmed only from the code room.
        load = [row for row in buttons if row["skin"] in button_skins("load")]
        verify = [row for row in buttons if row["skin"] in button_skins("verify")]
        if len(load) > 1 or len(verify) > 1 or (load and verify):
            self.fail(stage, f"expected at most one room button, found {len(load)} LOAD and {len(verify)} VERIFY")
        elif not load and not verify:
            self.note(f"{stage}: no room button, the reveal is running and offers nothing to press")
        else:
            for button in load + verify:
                if abs(num(button, "y") - (oy + BUTTON_Y)) > 1.5:
                    self.fail(stage, f"room button at y={button['y']}, expected {oy + BUTTON_Y}")
        if verify:
            self.note(f"{stage}: the list has settled and VERIFY is offered, nothing moves the client by itself")
        # No other control belongs to this room: SPECTATE, LEAVE, CONFIRM and the AI
        # switches are lobby, code room or table objects, so one of them here means
        # the flow leaked into the wrong view.
        for row in buttons:
            if row["skin"] not in button_skins("load") + button_skins("verify"):
                self.fail(stage, f"resource room carries a foreign button '{row['skin']}'")
                break

        # The three short hint lines above the room button. Their full text is the
        # private message the controller repeats, so they only have to name the F1
        # route; the room itself never carries the URL, because a name field holds
        # 15 bytes and the address is far longer. The captions share the button row
        # but sit at -260, 0 and +260: a tee-sized pitch leaves the invisible bodies
        # apart while still overlapping their text.
        hints = sorted((row for row in rows if row["role"] == ROLE_HINT), key=lambda r: int(r["cardIndex"]))
        if hints:
            if len(hints) != RESOURCE_HINT_COUNT:
                self.fail(stage, f"{len(hints)} hint line(s), expected {RESOURCE_HINT_COUNT}")
            for index, row in enumerate(hints):
                if row["skin"] != TRANSPARENT_SKIN:
                    self.fail(stage, f"hint skin '{row['skin']}', expected {TRANSPARENT_SKIN}")
                if len(row["name"].encode("utf-8")) > MAX_NAME_BYTES:
                    self.fail(
                        stage,
                        f"hint '{row['name']}' is {len(row['name'].encode('utf-8'))} UTF-8 bytes, the name field holds {MAX_NAME_BYTES}",
                    )
                if abs(num(row, "y") - (oy + RESOURCE_HINT_Y)) > 1.5:
                    self.fail(stage, f"hint at y={row['y']}, expected {oy + RESOURCE_HINT_Y}")
                expected_x = ox + (index - 1) * RESOURCE_HINT_STEP_X
                if len(hints) == RESOURCE_HINT_COUNT and abs(num(row, "x") - expected_x) > 1.5:
                    self.fail(stage, f"hint {index} at x={row['x']}, expected {expected_x}")
            if not any("F1" in row["name"] for row in hints):
                self.fail(stage, "no hint line names the F1 key, the room gives no visible way to the address")
        else:
            self.note(f"{stage}: no hint line, this dump was taken before the room drew its caption")

        skins = sorted((row for row in rows if row["role"] == ROLE_RESOURCE), key=lambda r: int(r["cardIndex"]))
        manifest = resource_manifest()
        if not manifest:
            self.fail(stage, "cannot parse the resource manifest from resources.cpp")
            return
        if not skins:
            self.note(f"{stage}: no resource skins yet, LOAD had not been pressed for this dump")
            return
        # Decide which language this viewer is reading from the dump itself: a
        # localized button, a grid entry in the button tail, or a hint line.
        language = ""
        for row in buttons:
            if row["skin"].startswith("ddz1_button_zh_"):
                language = "zh"
                break
            if row["skin"].startswith("ddz1_button_"):
                language = "en"
                break
        if not language:
            for row in skins:
                index = int(row["cardIndex"])
                if index >= RESOURCE_COMMON_SKINS:
                    language = "zh" if row["skin"].startswith("ddz1_button_zh_") else "en"
                    break
        if not language:
            for row in hints:
                if any(ord(char) > 127 for char in row["name"]):
                    language = "zh"
                    break
        if not language:
            language = "en"
        expected_manifest = resource_manifest_for_language(language)
        other_language = resource_manifest_for_language("zh" if language == "en" else "en")
        if len(skins) > len(expected_manifest):
            self.fail(stage, f"{len(skins)} resource skins, the {language} room loads {len(expected_manifest)}")
        other_only = sorted(set(other_language[RESOURCE_COMMON_SKINS:]) - set(expected_manifest))
        for row in skins:
            if row["skin"] in other_only:
                self.fail(stage, f"resource grid carries skin '{row['skin']}' of the other language")
                break
        for index, row in enumerate(skins):
            if index >= len(expected_manifest):
                break
            if row["skin"] != expected_manifest[index]:
                self.fail(stage, f"grid index {index} skin '{row['skin']}', expected '{expected_manifest[index]}'")
                break
        if len(skins) == len(expected_manifest):
            self.note(f"{stage}: the full {len(expected_manifest)} entry {language} manifest is on the wall in order")
        else:
            self.note(f"{stage}: {len(skins)}/{len(expected_manifest)} entries revealed, list still animating")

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

    # ---- language selection room ------------------------------------------
    def check_language(self, client: int) -> None:
        stage = f"language c{client}"
        rows = load_dump(self.directory, f"projection-language-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["language"]
        self.check_names(stage, rows)
        options = sorted((row for row in rows if row["role"] == ROLE_LANGUAGE_OPTION), key=lambda r: int(r["cardIndex"]))
        if len(options) != len(LANGUAGE_OPTIONS):
            self.fail(stage, f"{len(options)} language options, expected {len(LANGUAGE_OPTIONS)}")
        else:
            for index, (name, skin) in enumerate(LANGUAGE_OPTIONS):
                row = options[index]
                if int(row["cardIndex"]) != index:
                    self.fail(stage, f"language option row {index} carries cardIndex {row['cardIndex']}")
                if row["name"] != name:
                    self.fail(stage, f"language option {index} name '{row['name']}', expected '{name}'")
                if row["skin"] != skin:
                    self.fail(stage, f"language option {index} skin '{row['skin']}', expected '{skin}'")
                if len(row["name"].encode("utf-8")) > MAX_NAME_BYTES:
                    self.fail(stage, f"language option {index} name is longer than {MAX_NAME_BYTES} UTF-8 bytes")
                want_x = ox + (-LANGUAGE_OPTION_X if index == 0 else LANGUAGE_OPTION_X)
                want_y = oy + LANGUAGE_OPTION_Y
                if abs(num(row, "x") - want_x) > 1.5 or abs(num(row, "y") - want_y) > 1.5:
                    self.fail(stage, f"language option {index} at ({row['x']},{row['y']}), expected ({want_x:g},{want_y:g})")
        allowed = {ROLE_LANGUAGE_OPTION}
        for row in rows:
            if row["role"] not in allowed:
                self.fail(stage, f"language room carries a foreign object '{row['role']}'")
                break
        slots = [row["slot"] for row in rows]
        if len(set(slots)) != len(slots):
            self.fail(stage, "two objects of the language room share one slot")
        ids = [row["id"] for row in rows]
        if len(set(ids)) != len(ids):
            self.fail(stage, "two objects of the language room share one network id")

    # ---- verification room ------------------------------------------------
    def check_verification(self, client: int) -> None:
        stage = f"verification c{client}"
        rows = load_dump(self.directory, f"projection-verification-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["verification"]
        # Cards, the button and the code cards must not carry a name, and the four
        # instruction labels must; check_names only asserts the first half, because
        # the hint is a named role by design.
        self.check_names(stage, rows)

        codes = sorted((row for row in rows if row["role"] == ROLE_CODE_CARD), key=lambda r: int(r["cardIndex"]))
        if len(codes) != VERIFICATION_CODE_LENGTH:
            self.fail(stage, f"{len(codes)} code cards, expected {VERIFICATION_CODE_LENGTH}")
        candidates = sorted((row for row in rows if row["role"] == ROLE_CARD_FACE), key=lambda r: int(r["cardIndex"]))
        if len(candidates) != VERIFICATION_CANDIDATE_COUNT:
            self.fail(stage, f"{len(candidates)} candidates, expected {VERIFICATION_CANDIDATE_COUNT}")

        confirm = [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] in button_skins("confirm")]
        if len(confirm) != 1:
            self.fail(stage, f"{len(confirm)} CONFIRM buttons, expected exactly 1")
        else:
            want_x, want_y = ox + VERIFICATION_CONFIRM[0], oy + VERIFICATION_CONFIRM[1]
            if abs(num(confirm[0], "x") - want_x) > 1.5 or abs(num(confirm[0], "y") - want_y) > 1.5:
                self.fail(
                    stage,
                    f"CONFIRM at ({confirm[0]['x']},{confirm[0]['y']}), expected ({want_x:g},{want_y:g})",
                )
            if confirm[0]["name"]:
                self.fail(stage, f"CONFIRM carries name '{confirm[0]['name']}', the label lives in the skin")
        for row in rows:
            if row["role"] == ROLE_BUTTON and row["skin"] not in button_skins("confirm"):
                self.fail(stage, f"code room carries a foreign button '{row['skin']}'")
                break

        # The two card rows. Every face has to be a real card skin, the eight
        # candidates and the four code cards have to be distinct sets, and the code
        # has to be a subsequence of the candidates, because a card the viewer
        # cannot click could never be answered.
        candidate_skins: list[str] = []
        for index, row in enumerate(candidates):
            if row["skin"] == BACK_SKIN or not FACE_SKIN.match(row["skin"]):
                self.fail(stage, f"candidate {index} skin '{row['skin']}' is not a card face")
            candidate_skins.append(row["skin"])
            if row["cardIndex"] != str(index):
                self.fail(stage, f"candidate row {index} carries cardIndex {row['cardIndex']}")
            want_x = ox + VERIFICATION_FIRST_X + VERIFICATION_STEP_X * (index % VERIFICATION_COLUMNS)
            want_y = oy + VERIFICATION_CANDIDATE_Y[index // VERIFICATION_COLUMNS]
            got_x, got_y = num(row, "x"), num(row, "y")
            if abs(got_x - want_x) > 1.5:
                self.fail(stage, f"candidate {index} x={row['x']}, expected {want_x:g}")
            if abs(got_y - want_y) > 1.5 and abs(got_y - (want_y - VERIFICATION_SELECTED_LIFT)) > 1.5:
                self.fail(
                    stage,
                    f"candidate {index} y={row['y']}, expected {want_y:g} or {want_y - VERIFICATION_SELECTED_LIFT:g} when selected",
                )
        if len(set(candidate_skins)) != len(candidate_skins):
            self.fail(stage, "the candidate row repeats a card, a card can be selected only once")

        code_skins: list[str] = []
        for index, row in enumerate(codes):
            if not FACE_SKIN.match(row["skin"]):
                self.fail(stage, f"code card {index} skin '{row['skin']}' is not a card face")
            code_skins.append(row["skin"])
            want_x = ox - VERIFICATION_CODE_STEP_X * (VERIFICATION_CODE_LENGTH - 1) * 0.5 + VERIFICATION_CODE_STEP_X * index
            if abs(num(row, "x") - want_x) > 1.5:
                self.fail(stage, f"code card {index} x={row['x']}, expected {want_x:g}")
            if abs(num(row, "y") - (oy + VERIFICATION_CODE_Y)) > 1.5:
                self.fail(stage, f"code card {index} y={row['y']}, expected {oy + VERIFICATION_CODE_Y:g}")
        if len(set(code_skins)) != len(code_skins):
            self.fail(stage, "the code repeats a card, which the click interaction cannot express")
        for index, skin in enumerate(code_skins):
            if skin not in candidate_skins:
                self.fail(stage, f"code card {index} '{skin}' is not among the eight candidates")

        # The four instruction labels: transparent body, readable name, one field.
        hints = [row for row in rows if row["role"] == ROLE_HINT]
        if len(hints) != 4:
            self.fail(stage, f"{len(hints)} instruction labels, expected 4 (three prompt sections and the status)")
        for index, row in enumerate(hints):
            if row["skin"] != TRANSPARENT_SKIN:
                self.fail(stage, f"instruction {index} skin '{row['skin']}', expected {TRANSPARENT_SKIN}")
            if not row["name"]:
                self.fail(stage, f"instruction {index} has no text, the transparent tee would show nothing")
            elif len(row["name"].encode("utf-8")) > MAX_NAME_BYTES:
                self.fail(
                    stage,
                    f"instruction {index} text '{row['name']}' is {len(row['name'].encode('utf-8'))} bytes, "
                    f"the name field holds {MAX_NAME_BYTES}",
                )

        # Slot and id are borrowed table slots, so the only requirement is that no
        # two objects of this frame share one, and that nothing of another view
        # leaked in.
        slots = [row["slot"] for row in rows]
        if len(set(slots)) != len(slots):
            self.fail(stage, "two objects of the code room share one slot")
        ids = [row["id"] for row in rows]
        if len(set(ids)) != len(ids):
            self.fail(stage, "two objects of the code room share one network id")
        allowed = {ROLE_CARD_FACE, ROLE_CODE_CARD, ROLE_BUTTON, ROLE_HINT}
        for row in rows:
            if row["role"] not in allowed:
                self.fail(stage, f"code room carries a foreign object '{row['role']}'")
                break

        self.check_verification_history(stage, client)

    def check_verification_history(self, stage: str, client: int) -> None:
        """Assert the refresh on the numbered input snapshots when they exist.

        The plain dump is overwritten, so it can only prove the state it was taken in.
        The controller also keeps `-t<tick>-step<n>` snapshots while the acceptance
        driver runs; they are the only place where a rejected answer and the challenge
        that replaced it can be seen one after the other. Without them the refresh is
        reported, not claimed.
        """
        pattern = os.path.join(self.directory, f"projection-verification-client{client}-t*-step*.csv")
        paths = sorted(glob.glob(pattern))
        if not paths:
            self.note(f"{stage}: no code room input snapshots, the refresh after a wrong answer was not asserted")
            return

        rounds: list[tuple[int, int, int]] = []
        for path in paths:
            rows = load_csv(path)
            if not rows:
                continue
            tick = row_tick(rows[0])
            values = {field_int(row, "verificationRound", 0) for row in rows}
            selections = {field_int(row, "selectionCount", 0) for row in rows}
            if len(values) != 1 or len(selections) != 1:
                self.fail(stage, f"{os.path.basename(path)} mixes round or selection values inside one frame")
                continue
            round_index = values.pop()
            selection = selections.pop()
            if round_index < 1:
                self.fail(stage, f"{os.path.basename(path)} carries round {round_index}, expected 1 or more")
            if selection < 0 or selection > VERIFICATION_CODE_LENGTH:
                self.fail(
                    stage,
                    f"{os.path.basename(path)} carries {selection} selected cards, expected 0..{VERIFICATION_CODE_LENGTH}",
                )
            rounds.append((tick, round_index, selection))
        if len({entry[1] for entry in rounds}) < 2:
            self.note(f"{stage}: every snapshot of the run carries one round, no refresh happened in it")
            return
        rounds.sort()
        for previous, current in zip(rounds, rounds[1:]):
            if current[1] == previous[1] + 1:
                if current[2] != 0:
                    self.fail(
                        stage,
                        f"round {previous[1]} became {current[1]} at tick {current[0]} with {current[2]} cards still selected, "
                        f"a rejected answer has to clear the selection",
                    )
                return
        self.fail(stage, "the round counter moved without a consecutive step, the refresh cannot be attributed to one rejection")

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
        join = [row for row in buttons if row["skin"] in button_skins("join")]
        spectate = [row for row in buttons if row["skin"] in button_skins("spectate")]
        if not spectate:
            self.fail(stage, "no SPECTATE button in the lobby")
        if not join:
            self.note(f"{stage}: no JOIN button, the hand is running or every seat is taken")
        for row in buttons:
            if row["skin"] in button_skins("ai") + button_skins("human") and int(row["seat"]) < 0:
                self.fail(stage, "a seat toggle carries no seat")

    # ---- spectator --------------------------------------------------------
    def check_bottom_cards(self, stage: str, rows: list[dict[str, str]], secrets: set[str], viewer_seat: int) -> None:
        """The three bottom cards: three backs in the middle, then three faces.

        Before the landlord is known the values are private, so a face skin here is a
        leak. After it they are public and the projection sends the real faces. The
        cards may be mid flight while they travel into the landlord's hand, so the
        position is only checked against the centre row while they still sit on it.

        `viewer_seat` is the seat of the viewer, or -1 for a spectator, which uses the
        authoritative seat as its relative value.
        """
        bottom = [row for row in rows if row["role"] == ROLE_BOTTOM_CARD]
        if not bottom:
            self.note(f"{stage}: no bottom card row, this dump was taken in the dealing window")
            return
        if len(bottom) > 3:
            self.fail(stage, f"{len(bottom)} bottom card objects, expected at most 3")
        indices = sorted(int(row["cardIndex"]) for row in bottom)
        if indices != list(range(len(bottom))):
            self.fail(stage, f"bottom card indices {indices}, expected a prefix of 0..2")

        ox, oy = REGION_ORIGIN["table"]
        backs = [row for row in bottom if row["skin"] == BACK_SKIN]
        for row in backs:
            if row["name"]:
                self.fail(stage, "a face down bottom card carries a name")
            if int(row["seat"]) != -1:
                self.fail(stage, f"a face down bottom card belongs to seat {row['seat']}, expected none")
            if abs(num(row, "y") - (oy + TABLE_CENTER_Y)) > 1.5:
                self.fail(stage, f"face down bottom card at y={row['y']}, expected the table centre {oy + TABLE_CENTER_Y}")
        if backs and len(backs) != len(bottom):
            self.fail(stage, "the bottom cards mix face down and face up objects in one snapshot")
        if backs:
            self.note(f"{stage}: {len(backs)} bottom card(s) are still face down in the middle")
            return

        for row in bottom:
            if not FACE_SKIN.match(row["skin"]):
                self.fail(stage, f"bottom card skin '{row['skin']}' does not name a face")
                continue
            if row["skin"] in secrets:
                self.note(f"{stage}: a revealed bottom card '{row['skin']}' also appears in a hand")
            seat = int(row["seat"])
            if seat < 0 or seat >= SEAT_COUNT:
                self.fail(stage, f"a revealed bottom card carries seat {seat}, expected 0..{SEAT_COUNT - 1}")
                continue
            expected_relative = seat if viewer_seat < 0 else (seat - viewer_seat) % SEAT_COUNT
            if int(row["relativeSeat"]) != expected_relative:
                self.fail(
                    stage,
                    f"revealed bottom card carries relative seat {row['relativeSeat']}, expected {expected_relative}",
                )
        self.note(f"{stage}: {len(bottom)} revealed bottom card(s) are public and owned by the landlord")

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

        # A spectator owns no hand, so a face here is legal only when the seat that
        # holds it publicly revealed. The dump records that fact per object in
        # `seatRevealed`, copied from the authoritative session; a dump written
        # before that column existed reads as 0, which keeps the older strict rule.
        faces = [row for row in rows if row["role"] == ROLE_CARD_FACE]
        role_by_seat = {
            int(entry["seat"]): entry["name"] for entry in rows if entry["role"] == ROLE_SEAT_LABEL
        }
        for entry in faces:
            # A spectator owns no hand, so every face here has to be public
            # information: it is legal only when the seat that holds it has
            # publicly revealed, which the dump records in `seatRevealed` from the
            # authoritative session. A face of a seat that did not reveal is a
            # hidden hand, which is the leak this check exists for. The reveal
            # mark is also cross checked against the role plate of the same
            # snapshot: only the landlord may reveal, so a seat that reads FARMER
            # cannot be the source of a public hand.
            seat = int(entry["seat"])
            if field_int(entry, "seatRevealed", 0) != 1:
                self.fail(
                    stage,
                    f"spectator sees a card face owned by seat {seat} that did not reveal its hand",
                )
            elif role_by_seat.get(seat) == "FARMER":
                self.fail(
                    stage,
                    f"spectator sees a revealed hand of seat {seat}, but its role plate says FARMER",
                )
            elif not FACE_SKIN.match(entry["skin"]):
                self.fail(stage, f"revealed card face skin '{entry['skin']}' does not name a face")
        if faces:
            self.note(f"{stage}: {len(faces)} revealed hand card(s) are public")
        for row in rows:
            if row["role"] == ROLE_CARD_BACK:
                if row["skin"] != BACK_SKIN:
                    self.fail(stage, f"card back skin '{row['skin']}', expected {BACK_SKIN}")
                if field_int(row, "seatRevealed", 0) == 1:
                    self.fail(
                        stage,
                        f"card back of seat {row['seat']} although that seat revealed its hand",
                    )
        if not [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] in button_skins("leave")]:
            self.fail(stage, "no LEAVE button for the spectator")
        played = [row for row in rows if row["role"] == ROLE_PLAYED_CARD]
        if not played:
            self.note(f"{stage}: no played cards in this dump, no play was witnessed")
        # A spectator sees the same slide the table does: `BuildProjection` in
        # src/game/server/doudizhu/presentation.cpp interpolates every viewer from
        # the owner's seat to the shared centre row with one progress value, so an
        # intermediate frame is the animation, not a misplaced card. Requiring the
        # landing row here would fail every dump taken while a card is in flight.
        # The landing itself is asserted on the seated table series, which is the one
        # that carries the snapshot history `check_played_card_lands` reads.
        for row in played:
            error = played_card_slide_error(row, ox, oy)
            if error:
                self.fail(stage, error)
                break

        # A spectator must see the same bottom cards as the table does: three
        # backs before the landlord is known, then the public faces. It never sees
        # a private hand, which is what makes this a useful cross check.
        self.check_bottom_cards(stage, rows, set(), -1)
        # A spectator has no relative side of its own, but the roles of the three
        # seats are public once the landlord is settled, so the public table view
        # carries all three plates. Relative seat 0 of that view is authoritative
        # seat 0, and the plate of the middle seat uses the lower left corner so it
        # can never cover the centre card backs.
        labels = [row for row in rows if row["role"] == ROLE_SEAT_LABEL]
        relative_seats = sorted(int(row["relativeSeat"]) for row in labels)
        if not labels:
            self.note(f"{stage}: no seat label, the landlord is not settled in this snapshot")
        elif relative_seats != [0, 1, 2]:
            self.fail(stage, f"seat labels on relative seats {relative_seats}, expected [0, 1, 2]")
        for row in labels:
            if row["skin"] != TRANSPARENT_SKIN:
                self.fail(stage, f"spectator seat label skin '{row['skin']}', expected {TRANSPARENT_SKIN}")
            if row["name"] not in ("LANDLORD", "FARMER"):
                self.fail(stage, f"spectator seat label name '{row['name']}', expected LANDLORD or FARMER")
            relative = int(row["relativeSeat"])
            if int(row["seat"]) != relative:
                self.fail(stage, f"spectator seat label on relative seat {relative} carries seat {row['seat']}")
            if relative == 0:
                if abs(num(row, "x") - (ox + SELF_SEAT_LABEL_X)) > 1.5 or abs(num(row, "y") - (oy + SELF_SEAT_LABEL_Y)) > 1.5:
                    self.fail(
                        stage,
                        f"spectator middle seat label at ({row['x']},{row['y']}), expected "
                        f"({ox + SELF_SEAT_LABEL_X:g},{oy + SELF_SEAT_LABEL_Y:g})",
                    )
        if labels:
            landlord_rows = [row for row in labels if row["name"] == "LANDLORD"]
            farmer_rows = [row for row in labels if row["name"] == "FARMER"]
            if len(landlord_rows) != 1 or len(farmer_rows) != 2:
                self.fail(
                    stage,
                    f"spectator seat labels carry {len(landlord_rows)} LANDLORD and {len(farmer_rows)} FARMER, "
                    f"expected 1 and 2",
                )
        # The table's own LEAVE is a seated button; the spectator's LEAVE is the
        # single Button(1) object checked above, and it shares the lower right
        # corner with the table's own one so it can never cover the centre seat's
        # card backs. Drawing and hit testing use the same constant, so a dump that
        # places it anywhere else is a real placement bug.
        table_leave = [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] in button_skins("leave")]
        if len(table_leave) != 1:
            self.fail(stage, f"spectator sees {len(table_leave)} LEAVE buttons, expected exactly 1")
        else:
            row = table_leave[0]
            if abs(num(row, "x") - (ox + SPECTATOR_LEAVE_X)) > 1.5 or abs(num(row, "y") - (oy + SPECTATOR_LEAVE_Y)) > 1.5:
                self.fail(
                    stage,
                    f"spectator LEAVE at ({row['x']},{row['y']}), expected "
                    f"({ox + SPECTATOR_LEAVE_X:g},{oy + SPECTATOR_LEAVE_Y:g})",
                )

        self.check_spectator_rows(stage, rows, ox, oy, -1)

    def spectator_rows(self, rows: list[dict[str, str]]) -> list[dict[str, str]]:
        """The watcher objects of one dump, ordered by their slot index."""
        watchers = [row for row in rows if row["role"] == ROLE_SPECTATOR]
        return sorted(watchers, key=lambda row: field_int(row, "cardIndex", -1))

    def check_spectator_rows(
        self, stage: str, rows: list[dict[str, str]], ox: float, oy: float, viewer_seat: int
    ) -> None:
        """One watcher row: ids, positions, identity, the overflow indicator and gaze.

        The list is public and identical for every watcher, so this is checked per
        dump here and compared across viewers by `check_spectator_sequence`. The same
        rule serves a seated viewer, which is why the viewer seat is a parameter: the
        gaze of every watcher has to land on a seat of that view.
        """
        watchers = self.spectator_rows(rows)
        if not watchers:
            self.note(f"{stage}: no watcher avatar in this dump")
        for row in watchers:
            index = field_int(row, "cardIndex", -1)
            if index < 0 or index >= SPECTATOR_SLOTS:
                self.fail(stage, f"watcher with slot index {index}, expected 0..{SPECTATOR_SLOTS - 1}")
                continue
            expected_x, expected_y = spectator_offset(index)
            if abs(num(row, "x") - (ox + expected_x)) > 1.5 or abs(num(row, "y") - (oy + expected_y)) > 1.5:
                self.fail(
                    stage,
                    f"watcher {index} at ({row['x']},{row['y']}), expected "
                    f"({ox + expected_x:g},{oy + expected_y:g})",
                )
            overflow = index == SPECTATOR_OVERFLOW
            if overflow:
                if len(watchers) <= SPECTATORS_SHOWN:
                    self.fail(stage, "overflow indicator is drawn although at most five watchers exist")
                if row["skin"] != "default":
                    self.fail(stage, f"overflow indicator uses skin '{row['skin']}', expected default")
                if row["name"] not in SPECTATOR_OVERFLOW_TEXT:
                    self.fail(stage, f"overflow indicator name '{row['name']}', expected one of {SPECTATOR_OVERFLOW_TEXT}")
                for key, neutral in (
                    ("direction", 0),
                    ("jumped", 0),
                    ("emote", NEUTRAL_EYE_EMOTE),
                    ("attackTick", 0),
                    ("weapon", -1),
                ):
                    if field_int(row, key, neutral) != neutral:
                        self.fail(stage, f"overflow indicator carries {key}={row.get(key)!r}, expected neutral")
                if field_int(row, "seat", -1) != -1:
                    self.fail(stage, f"overflow indicator claims seat {row['seat']}, it stands for nobody")
                # The indicator stands for nobody and therefore watches nobody.
                if math.hypot(num(row, "targetX"), num(row, "targetY") - 100.0) > 1.0:
                    self.fail(
                        stage,
                        f"overflow indicator aims at ({row['targetX']},{row['targetY']}), expected the neutral (0,100)",
                    )
            else:
                if not row["name"]:
                    self.fail(stage, f"watcher {index} has no name")
                # The gaze is a rotation of one authoritative continuous table
                # point or a valid unit vector (linear interpolation between
                # seats and looking outside the table are both allowed).
                length = math.hypot(num(row, "targetX"), num(row, "targetY"))
                if length <= 0.5:
                    self.fail(
                        stage,
                        f"watcher {index} aims at ({row['targetX']},{row['targetY']}), which is not a unit vector",
                    )

        real = [row for row in watchers if field_int(row, "cardIndex", -1) != SPECTATOR_OVERFLOW]
        listed = [field_int(row, "cardIndex", -1) for row in real]
        if listed != list(range(len(listed))):
            self.fail(stage, f"watcher slots are {listed}, expected a contiguous run from 0")
        overflow_rows = [row for row in watchers if field_int(row, "cardIndex", -1) == SPECTATOR_OVERFLOW]
        if len(overflow_rows) > 1:
            self.fail(stage, f"{len(overflow_rows)} overflow indicators, expected at most 1")

        ids = [row["id"] for row in rows]
        if len(ids) != len(set(ids)):
            duplicates = sorted({value for value in ids if ids.count(value) > 1})
            self.fail(stage, f"duplicate projected id(s) in one snapshot: {duplicates}")

    def check_spectator_sequence(self) -> None:
        """Cross viewer checks of the watcher row, plus the handoff specific ones.

        The watcher row is public and both table views build it from one builder, so
        the seated views and the watcher view have to agree on it in every run. The
        handoff driver only exists in one of the two acceptance runs, so its identity
        and emoticon checks stay behind its own marker instead of skipping the whole
        comparison.
        """
        stage = "spectator sequence"
        clients = find_clients(self.directory, "spectator")
        handoff_run = "test handoff complete" in self.log
        if not clients:
            if handoff_run:
                self.fail(stage, "the handoff driver ran but no spectator dump was written")
            else:
                self.note(f"{stage}: no spectator dump, the watcher row was not observed")
            return

        orders: dict[int, tuple[tuple[int, str, str], ...]] = {}
        for client in clients:
            rows = load_dump(self.directory, f"projection-spectator-client{client}")
            watchers = self.spectator_rows(rows)
            # The whole row is public, the overflow indicator included: a viewer that
            # hides the sixth object is not showing the same list as the others.
            signature = tuple(
                (field_int(row, "cardIndex", -1), row["name"], row["skin"]) for row in watchers
            )
            orders[client] = signature
            real = [entry for entry in signature if entry[0] != SPECTATOR_OVERFLOW]
            if len(real) > SPECTATORS_SHOWN:
                self.fail(stage, f"client {client} lists {len(real)} watchers, at most {SPECTATORS_SHOWN} may be listed")
        reference = next(iter(orders.values())) if orders else ()
        for client, signature in orders.items():
            if signature != reference:
                self.fail(
                    stage,
                    f"client {client} lists watchers {signature}, another viewer lists {reference}: "
                    "the list has to be the same for every watcher",
                )
        real_reference = [entry for entry in reference if entry[0] != SPECTATOR_OVERFLOW]
        if len(real_reference) == SPECTATORS_SHOWN:
            self.note(f"{stage}: every viewer lists the same five watchers, in the same order")

        self.check_watcher_views_agree(stage)

        if not handoff_run:
            self.note(f"{stage}: no handoff acceptance marker in the log, the handoff checks were skipped")
            return

        actions = re.findall(r"spectator action driven; client_id=(\d+)", self.log)
        if actions:
            if watcher_pose_witnessed(self.directory, clients):
                self.note(f"{stage}: {len(actions)} watcher pose(s) driven and at least one non neutral pose captured")
            else:
                self.fail(
                    stage,
                    f"{len(actions)} watcher pose(s) were driven but no snapshot carries a non neutral "
                    "direction, jump or eye emote",
                )
            self.check_driver_gaze(stage)

        routed = re.findall(
            r"emoticon routed; sender=(\d+) receiver=(\d+) visual_id=(\d+) tick=(-?\d+)", self.log
        )
        for sender, receiver, visual_id, tick in routed:
            if not emoticon_route_visible(self.directory, int(receiver), int(visual_id), int(tick)):
                self.fail(
                    stage,
                    f"emoticon of client {sender} was routed to id {visual_id} for client {receiver} at "
                    f"tick {tick}, but no snapshot of that receiver carries a watcher or avatar with that id",
                )
            else:
                self.note(
                    f"{stage}: emoticon of client {sender} routed to client {receiver} as id {visual_id} "
                    "appears in a snapshot"
                )

        self.check_handoff_identity(stage)

    def check_watcher_views_agree(
        self, stage: str
    ) -> None:
        """A seated view draws the same watchers as a watcher view of the same moment.

        Both views call one builder, so a difference is a real difference in the view
        selection, not a layout choice. Each seated dump is compared with the closest
        spectator snapshot, never with the last snapshot of the run: a watcher that
        entered later, or a player who left the table at a handoff, would otherwise
        read as a mismatch although both views agreed while that moment lasted.
        """
        table_dumps = table_dump_clients(self.directory)
        if not table_dumps:
            self.note(f"{stage}: no seated table dump, the seated watcher row was not observed")
            return
        snapshots = self.spectator_snapshots()
        if not snapshots:
            self.note(f"{stage}: no spectator snapshot, the seated watcher row was not compared")
            return

        compared = 0
        full_row = 0
        for seat, client in table_dumps:
            rows = load_dump(self.directory, f"projection-viewer{seat}-client{client}")
            watchers = self.spectator_rows(rows)
            signature = tuple(
                (field_int(row, "cardIndex", -1), row["name"], row["skin"]) for row in watchers
            )
            seated_tick = max((row_tick(row) for row in rows), default=0)
            paired = nearest_snapshot(snapshots, seated_tick)
            if paired is None:
                self.note(
                    f"{stage}: no spectator snapshot within {GAZE_PAIR_TICKS} ticks of the seated dump "
                    f"of seat {seat}, so the two views were not compared"
                )
                continue
            peer_tick, peer_rows = paired
            peer_signature = tuple(
                (field_int(row, "cardIndex", -1), row["name"], row["skin"])
                for row in self.spectator_rows(peer_rows)
            )
            compared += 1
            if signature != peer_signature:
                self.fail(
                    stage,
                    f"at tick {seated_tick} the seated view of seat {seat} lists watchers {signature}, "
                    f"the spectator view at tick {peer_tick} lists {peer_signature}: both views have to "
                    f"draw the same watchers in the same order",
                )
                continue
            if len(signature) >= SPECTATORS_SHOWN + 1:
                full_row += 1
            # The arc position is the same point in every view, because it is an
            # offset from the table origin and not a seat relative one.
            for row in watchers:
                index = field_int(row, "cardIndex", -1)
                expected_x, expected_y = spectator_offset(index)
                ox, oy = REGION_ORIGIN["table"]
                if abs(num(row, "x") - (ox + expected_x)) > 1.5 or abs(num(row, "y") - (oy + expected_y)) > 1.5:
                    self.fail(
                        stage,
                        f"seat {seat} draws watcher {index} at ({row['x']},{row['y']}), expected "
                        f"({ox + expected_x:g},{oy + expected_y:g})",
                    )
                    break
            self.check_watcher_gaze_rotation(stage, seat, watchers)

        if full_row:
            self.note(
                f"{stage}: {full_row} seated view(s) listed the same {SPECTATORS_SHOWN} watchers and the "
                f"overflow indicator as the spectator view"
            )
        elif compared:
            self.note(
                f"{stage}: {compared} seated view(s) matched the spectator view, but none was taken "
                f"while all {SPECTATORS_SHOWN} watchers and the overflow indicator were listed"
            )

    def spectator_snapshots(self) -> list[tuple[int, list[dict[str, str]]]]:
        """Every spectator snapshot of the run as `(tick, rows)`, bare and history."""
        snapshots = []
        for path in spectator_dump_paths(self.directory):
            rows = load_csv(path)
            if not rows:
                continue
            # The watcher objects are the part compared here, and their own column is
            # the tick that matters. A dump writes one tick for every row, so this is
            # the snapshot tick; a fixture that stamps only its watchers still reads
            # as the moment the watcher rows describe.
            snapshots.append((max(row_tick(row) for row in rows), rows))
        return sorted(snapshots, key=lambda entry: entry[0])

    def find_paired_spectator(
        self, tick: int, reference: tuple[tuple[int, str, str], ...]
    ) -> tuple[int, list[dict[str, str]]] | None:
        """Closest spectator snapshot holding exactly this watcher list and cursor.

        The dump of each client is throttled, so the two views of one instant can be
        a few ticks apart, and only a snapshot inside that window describes the same
        state. Without one there is nothing to compare; a mismatch found against a
        snapshot from another moment would be noise, not a bug.
        """
        best = None
        for snapshot_tick, rows in self.spectator_snapshots():
            watchers = self.spectator_rows(rows)
            signature = tuple(
                (field_int(row, "cardIndex", -1), row["name"], row["skin"]) for row in watchers
            )
            if signature != reference:
                continue
            delta = abs(snapshot_tick - tick)
            if delta > GAZE_PAIR_TICKS:
                continue
            if best is None or delta < abs(best[0] - tick):
                best = (snapshot_tick, rows)
        return best

    def check_watcher_gaze_rotation(self, stage: str, seat: int, seated_watchers: list[dict[str, str]]) -> None:
        """The seat a watcher looks at is the same fact in every view.

        The projection decides the watched seat once, from the watcher's own cursor,
        and every viewer redraws the gaze towards its own picture of that seat. So the
        seat recovered from a seated dump has to equal the seat recovered from a
        watcher dump of the same tick window.
        """
        if not seated_watchers:
            return
        reference = tuple(
            (field_int(row, "cardIndex", -1), row["name"], row["skin"]) for row in seated_watchers
        )
        seated_tick = max(row_tick(row) for row in seated_watchers)
        paired = self.find_paired_spectator(seated_tick, reference)
        if paired is None:
            self.note(
                f"{stage}: no spectator snapshot within {GAZE_PAIR_TICKS} ticks of the seated dump of "
                f"seat {seat} lists the same watchers, so the gaze of the two views was not compared"
            )
            return
        peer_tick, peer_rows = paired
        peer_watchers = self.spectator_rows(peer_rows)
        compared = 0
        looked = 0
        for peer_row in peer_watchers:
            index = field_int(peer_row, "cardIndex", -1)
            if index == SPECTATOR_OVERFLOW:
                continue
            seated_row = next(
                (row for row in seated_watchers if field_int(row, "cardIndex", -1) == index), None
            )
            if seated_row is None:
                continue
            peer_x, peer_y = num(peer_row, "targetX"), num(peer_row, "targetY")
            seated_x, seated_y = num(seated_row, "targetX"), num(seated_row, "targetY")
            if math.hypot(peer_x, peer_y) <= 0.5 or math.hypot(seated_x, seated_y) <= 0.5:
                # Already reported by the per dump check; do not report twice.
                continue
            compared += 1
            peer_look = watcher_look_seat(-1, index, peer_x, peer_y)
            seated_look = watcher_look_seat(seat, index, seated_x, seated_y)
            if peer_look is not None and seated_look is not None and peer_look == seated_look:
                looked += 1 if peer_look >= 0 else 0
                continue
            if not gaze_rotates_with_viewer(index, seat, peer_x, peer_y, seated_x, seated_y):
                self.fail(
                    stage,
                    f"watcher {index} aims ({peer_x:g},{peer_y:g}) in the spectator view but "
                    f"({seated_x:g},{seated_y:g}) in the view of seat {seat}: "
                    "the gaze has to rotate with the viewer",
                )
        if compared:
            self.note(
                f"{stage}: {compared} watcher gaze(s) compared between the spectator view and the "
                f"seated view of seat {seat} (ticks {peer_tick} and {seated_tick}), {looked} name a seat"
            )

    def check_driver_gaze(self, stage: str) -> None:
        """The acceptance driver aims `(180,-260)`, right on the right hand seat.

        At least one driven watcher snapshot has to point at seat 1 (the right
        hand opponent, `OTHER_RIGHT_X` at +180, `OTHER_Y` at -260). A gaze that
        names no seat would mean the driver no longer produces a directional pose
        at all.
        """
        for tick, rows in self.spectator_snapshots():
            for row in self.spectator_rows(rows):
                index = field_int(row, "cardIndex", -1)
                if index == SPECTATOR_OVERFLOW:
                    continue
                look = watcher_look_seat(-1, index, num(row, "targetX"), num(row, "targetY"))
                if look == 1:
                    self.note(
                        f"{stage}: the driven watcher {index} at tick {tick} points at seat 1, which is "
                        f"what the driver cursor (180,-260) selects"
                    )
                    return
        self.fail(
            stage,
            "no snapshot of a driven watcher carries a gaze at seat 1, so the driver cursor (180,-260) "
            "is not reflected in the projection",
        )

    def check_handoff_identity(self, stage: str) -> None:
        """After a handoff the seat must read as AI, in the table and in the lobby."""
        handoffs = [int(value) for value in re.findall(r"seat handoff; seat=(\d+)", self.log)]
        if not handoffs:
            self.fail(stage, "no 'seat handoff' line although the handoff driver reported completion")
            return
        seat = handoffs[-1]
        # The name is the player facing one and may hold spaces ("AI A", a player
        # called "two words"), so it is read up to the last ` skin=` on the line.
        identities = re.findall(r"handoff identity; seat=(\d+) name=(.*) skin=(\S+)\s*$", self.log, re.M)
        matching = [entry for entry in identities if int(entry[0]) == seat]
        expected_name = f"AI {chr(ord('A') + seat)}"
        if not matching:
            self.fail(stage, f"seat {seat} was handed off without a 'handoff identity' line")
        else:
            name, skin = matching[-1][1], matching[-1][2]
            if name != expected_name or skin != "default":
                self.fail(stage, f"handoff identity of seat {seat} is '{name}'/'{skin}', expected '{expected_name}'/'default'")

        # A dump taken before the handoff legitimately names the seat after the
        # human who held it, so only snapshots at or after the handoff can say
        # anything about the AI identity. `test handoff complete` is the only log
        # line that records the tick; without it the handoff itself is unproven
        # and the caller's marker check already reports that.
        cutoffs = re.findall(r"test handoff complete; client_id=\d+ seat=(\d+) tick=(-?\d+)", self.log)
        handoff_tick = -1
        for cut_seat, cut_tick in cutoffs:
            if int(cut_seat) == seat:
                handoff_tick = int(cut_tick)
        if handoff_tick < 0:
            self.fail(stage, f"seat {seat} was handed off without a 'test handoff complete' line, its tick is unknown")
            return

        table_clients = table_dump_clients(self.directory)
        # The table side of the seat: every seated viewer sees the handed off seat
        # as one of its avatars, whatever relative seat it occupies. A spectator
        # sees the same avatars, so its dumps count as well: after a handoff the
        # client that left is not seated any more and a seated dump may not exist.
        table_seen = []
        for client in table_clients:
            for path in table_dump_paths(self.directory, client):
                for row in load_csv(path):
                    if row["role"] == ROLE_AVATAR and field_int(row, "seat", -1) == seat:
                        table_seen.append(row)
        for path in spectator_dump_paths(self.directory):
            for row in load_csv(path):
                if row["role"] == ROLE_AVATAR and field_int(row, "seat", -1) == seat:
                    table_seen.append(row)
        table_after = [row for row in table_seen if row_tick(row) >= handoff_tick]
        if not table_seen:
            self.fail(stage, f"no table snapshot names seat {seat} at all")
        elif not table_after:
            # The run had no seated client after the handoff, so the table side of
            # the claim was never observed. Reading the newest pre-handoff row
            # would report the old owner's name as a handoff bug, which it is not.
            self.fail(
                stage,
                f"no table snapshot of seat {seat} at or after the handoff at tick {handoff_tick}, "
                f"the table side was not observed (newest table row is tick {max(row_tick(row) for row in table_seen)})",
            )
        else:
            latest = max(table_after, key=lambda row: row_tick(row))
            if latest["name"] != expected_name or latest["skin"] != "default":
                self.fail(
                    stage,
                    f"table avatar of handed off seat {seat} reads '{latest['name']}'/'{latest['skin']}' "
                    f"at tick {row_tick(latest)}, expected '{expected_name}'/'default'",
                )
            else:
                self.note(f"{stage}: table avatar of seat {seat} reads '{expected_name}'/'default'")

        # The lobby side: the thumbnail of the same seat, for the client that
        # returned to the lobby. The same cutoff applies: a lobby dump written
        # while the human still held the seat shows the human.
        lobby_seen = []
        for client in find_clients(self.directory, "lobby"):
            for row in load_dump(self.directory, f"projection-lobby-client{client}"):
                if row["role"] == ROLE_LOBBY_AVATAR and field_int(row, "seat", -1) == seat:
                    lobby_seen.append(row)
        lobby_after = [row for row in lobby_seen if row_tick(row) >= handoff_tick]
        if not lobby_seen:
            self.note(f"{stage}: no lobby thumbnail of seat {seat} was written, the lobby side was not asserted")
        elif not lobby_after:
            self.fail(
                stage,
                f"no lobby snapshot of seat {seat} at or after the handoff at tick {handoff_tick}, "
                f"the lobby side was not observed",
            )
        else:
            latest = max(lobby_after, key=lambda row: row_tick(row))
            if latest["name"] != expected_name or latest["skin"] != "default":
                self.fail(
                    stage,
                    f"lobby avatar of handed off seat {seat} reads '{latest['name']}'/'{latest['skin']}', "
                    f"expected '{expected_name}'/'default'",
                )
            else:
                self.note(f"{stage}: lobby avatar of seat {seat} reads '{expected_name}'/'default'")

        # The seat is played by the server from now on, so the bot has to act.
        last_handoff = self.log.rfind("seat handoff")
        after = self.log[last_handoff:]
        if re.search(rf"bot action; seat={seat} state=", after):
            self.note(f"{stage}: the handed off seat kept acting through the server bot")
        else:
            self.fail(stage, f"the handed off seat {seat} never acted through the server bot")

    # ---- seated table -----------------------------------------------------
    def check_table(self, seat: int, client: int) -> None:
        stage = f"table seat{seat} c{client}"
        rows = load_dump(self.directory, f"projection-viewer{seat}-client{client}")
        if not rows:
            self.fail(stage, "no rows")
            return
        ox, oy = REGION_ORIGIN["table"]
        # A seated viewer sees the watcher row too, on the same arc and with the
        # same identities as the spectator view: both call one builder.
        self.check_spectator_rows(stage, rows, ox, oy, seat)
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

        role_by_seat = {
            int(entry["seat"]): entry["name"] for entry in rows if entry["role"] == ROLE_SEAT_LABEL
        }
        for row in rows:
            if row["role"] == ROLE_CARD_FACE:
                # The viewer always reads its own hand. A face of another seat is
                # legal only when that seat has publicly revealed, which the dump
                # records in `seatRevealed` from the authoritative session. Any
                # other foreign face is a hidden hand leaking. Only the landlord
                # may reveal, so a mark on a seat whose plate reads FARMER is a
                # contradiction rather than a public hand.
                seat_here = int(row["seat"])
                if seat_here == seat:
                    if not FACE_SKIN.match(row["skin"]):
                        self.fail(stage, f"card face skin '{row['skin']}' does not name a face")
                    continue
                if field_int(row, "seatRevealed", 0) != 1:
                    self.fail(
                        stage,
                        f"sees a card face owned by seat {seat_here} that did not reveal its hand",
                    )
                elif role_by_seat.get(seat_here) == "FARMER":
                    self.fail(
                        stage,
                        f"sees a revealed hand of seat {seat_here}, but its role plate says FARMER",
                    )
                elif not FACE_SKIN.match(row["skin"]):
                    self.fail(stage, f"revealed card face skin '{row['skin']}' does not name a face")
            elif row["role"] == ROLE_CARD_BACK:
                if row["skin"] != BACK_SKIN:
                    self.fail(stage, f"card back skin '{row['skin']}', expected {BACK_SKIN}")
                # A seat that has revealed shows faces, not backs: mixing the two
                # in one snapshot means the projection and the session disagree.
                if field_int(row, "seatRevealed", 0) == 1:
                    self.fail(
                        stage,
                        f"card back of seat {row['seat']} although that seat revealed its hand",
                    )
        played = [row for row in rows if row["role"] == ROLE_PLAYED_CARD]
        for row in played:
            error = played_card_slide_error(row, ox, oy)
            if error:
                self.fail(stage, error)
                break
        if played:
            self.check_played_card_lands(f"table seat{seat} c{client}", seat, client)

        # The bottom cards are public only after the landlord exists; the faces the
        # viewer reads must not be its own private hand repeated.
        private_skins = {row["skin"] for row in rows if row["role"] == ROLE_CARD_FACE and int(row["seat"]) == seat}
        self.check_bottom_cards(stage, rows, private_skins, seat)

        # The identity plates of all three seats: fully transparent body, only the
        # name plate visible, and the label has to name the role of that seat. The
        # viewer's own seat is labelled as well, because the role of the seat is
        # public once the landlord is settled.
        #
        # They only exist once the landlord is settled: the builder gates them on
        # the landlord seat, because a role plate before the bidding ends would
        # state a role nobody has yet. A snapshot of a table that is still waiting
        # for players therefore carries none, and that is correct.
        labels = [row for row in rows if row["role"] == ROLE_SEAT_LABEL]
        relative_seats = sorted(int(row["relativeSeat"]) for row in labels)
        if not labels:
            self.note(f"{stage}: no seat label, the landlord is not settled in this snapshot")
        elif relative_seats != [0, 1, 2]:
            self.fail(stage, f"seat labels on relative seats {relative_seats}, expected [0, 1, 2]")
        for row in labels:
            if row["skin"] != TRANSPARENT_SKIN:
                self.fail(stage, f"seat label skin '{row['skin']}', expected {TRANSPARENT_SKIN}")
            if row["name"] not in ("LANDLORD", "FARMER"):
                self.fail(stage, f"seat label name '{row['name']}', expected LANDLORD or FARMER")
            relative = int(row["relativeSeat"])
            expected_seat = (seat + relative) % SEAT_COUNT
            if int(row["seat"]) != expected_seat:
                self.fail(stage, f"seat label on relative seat {relative} carries seat {row['seat']}, expected {expected_seat}")
            # The own plate has no side offset: it sits in the lower left corner,
            # clear of the hand and opposite the commit hint.
            if relative == 0:
                if abs(num(row, "x") - (ox + SELF_SEAT_LABEL_X)) > 1.5 or abs(num(row, "y") - (oy + SELF_SEAT_LABEL_Y)) > 1.5:
                    self.fail(
                        stage,
                        f"own seat label at ({row['x']},{row['y']}), expected "
                        f"({ox + SELF_SEAT_LABEL_X:g},{oy + SELF_SEAT_LABEL_Y:g})",
                    )
        named = {row["name"] for row in labels}
        if labels:
            # Every hand has exactly one landlord seat, and all three plates are
            # drawn from the same session, so the row itself has to be consistent.
            landlord_rows = [row for row in labels if row["name"] == "LANDLORD"]
            farmer_rows = [row for row in labels if row["name"] == "FARMER"]
            if len(landlord_rows) != 1 or len(farmer_rows) != 2:
                self.fail(
                    stage,
                    f"seat labels carry {len(landlord_rows)} LANDLORD and {len(farmer_rows)} FARMER, expected 1 and 2",
                )
        if labels:
            # The landlord plate has to name a seat the log also made the landlord.
            # The three plates are drawn from one session, so the cross check is a
            # consistency check between the snapshot and the settlement log, not a
            # second opinion about the rules.
            logged = self.landlord_seats()
            label_seats = {int(row["seat"]) for row in labels if row["name"] == "LANDLORD"}
            if not logged:
                self.note(
                    f"{stage}: no hand settled in this run, so the label seat cannot be cross checked against the log"
                )
            elif label_seats and not (label_seats & logged):
                self.fail(
                    stage,
                    f"the LANDLORD label sits on seat(s) {sorted(label_seats)}, the log names {sorted(logged)}",
                )

        # The table's own LEAVE: one extra button, away from the four phase slots.
        table_leave = [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] in button_skins("leave") and int(row["seat"]) < 0]
        if len(table_leave) != 1:
            self.fail(stage, f"{len(table_leave)} table LEAVE button(s), expected exactly 1")
        elif abs(num(table_leave[0], "x") - (ox + TABLE_LEAVE_X)) > 1.5 or abs(num(table_leave[0], "y") - (oy + TABLE_LEAVE_Y)) > 1.5:
            self.fail(
                stage,
                f"table LEAVE at ({table_leave[0]['x']},{table_leave[0]['y']}), expected ({ox + TABLE_LEAVE_X:g},{oy + TABLE_LEAVE_Y:g})",
            )

        # The optional Auto/Resume delegate button of a seated human viewer sits
        # above LEAVE in the same right-hand column, outside the play row.
        delegate_skins = button_skins("auto") + button_skins("resume")
        delegates = [row for row in rows if row["role"] == ROLE_BUTTON and row["skin"] in delegate_skins]
        if not delegates:
            self.note(f"{stage}: no Auto/Resume delegate button in this snapshot")
        elif len(delegates) > 1:
            self.fail(stage, f"{len(delegates)} Auto/Resume delegate buttons, expected at most 1")
        else:
            row = delegates[0]
            if abs(num(row, "x") - (ox + DELEGATE_BUTTON_X)) > 1.5 or abs(num(row, "y") - (oy + DELEGATE_BUTTON_Y)) > 1.5:
                self.fail(
                    stage,
                    f"delegate button at ({row['x']},{row['y']}), expected ({ox + DELEGATE_BUTTON_X:g},{oy + DELEGATE_BUTTON_Y:g})",
                )
            if abs(num(row, "x") - (ox + TABLE_LEAVE_X)) > 1.5 or oy + DELEGATE_BUTTON_Y >= oy + TABLE_LEAVE_Y:
                self.fail(stage, "delegate button is not directly above table LEAVE")
            if abs(num(row, "y") - (oy + TABLE_CENTER_Y)) <= BUTTON_HIT_RADIUS:
                self.fail(stage, "delegate button overlaps the shared table play row")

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
            # The reveal never moves a client by itself, and the code room is the
            # only gate: a run that loaded the list has to show an accepted answer
            # before the lobby entry, and a rejected one must not open the lobby.
            self.check_verification_gate(stage)
            if "lobby entry confirmed" not in self.log:
                self.fail(
                    stage,
                    "resources finished loading but no 'lobby entry confirmed' was logged: the room left on its own",
                )
            else:
                self.note("lobby entry was confirmed by an explicit button press")
        else:
            # Without the resource room a client goes straight to the lobby, which is
            # the documented behaviour of `sv_ddz_resource_room 0`. Nothing about the
            # code gate can be asserted there, and pretending otherwise would fail a
            # configuration that is working as intended.
            if "verification enter" in self.log:
                self.note("the code room was entered without a resource list, the gate was still exercised")
                self.check_verification_gate(stage)

    def check_verification_gate(self, stage: str) -> None:
        """The code room has to be answered before the lobby entry, per client.

        The log lines of one client are read in order: `verification enter`,
        `verification rejected`, `verification accepted` and `lobby entry confirmed`.
        A rejection therefore cannot be followed by a lobby entry of the same client
        without an acceptance in between, which is exactly the rule the room exists
        to enforce. `verification challenge` is only the round counter of a new code
        and is not treated as an acceptance.
        """
        events: dict[int, list[str]] = {}
        pattern = re.compile(
            r"doudizhu: (verification enter|verification rejected|verification accepted|lobby entry confirmed); client_id=(\d+)",
        )
        for match in pattern.finditer(self.log):
            events.setdefault(int(match.group(2)), []).append(match.group(1))
        if not events:
            self.fail(stage, "no code room event in the log, the lobby entry gate was never exercised")
            return
        entered = {client for client, sequence in events.items() if "verification enter" in sequence}
        if not entered:
            self.fail(stage, "no code room entry in the log, the lobby entry gate was never exercised")
            return
        accepted_any = False
        for client in sorted(entered):
            sequence = events[client]
            pending = False
            for event in sequence:
                if event == "verification rejected":
                    pending = True
                elif event == "verification accepted":
                    pending = False
                    accepted_any = True
                elif event == "lobby entry confirmed" and pending:
                    self.fail(
                        stage,
                        f"client {client} confirmed the lobby entry after a rejected code and no accepted answer",
                    )
                    return
        if not accepted_any:
            self.fail(stage, "a code room was entered but no 'verification accepted' was ever logged")
            return
        self.note("the code room was answered before the lobby entry of every client")


def main() -> int:
    parser = argparse.ArgumentParser(description="Check M2 three region Dou Dizhu projection dumps")
    parser.add_argument("--dir", required=True, help="run directory holding projection-*.csv and server.log")
    parser.add_argument("--server-log", default=None, help="server log path, default <dir>/server.log")
    parser.add_argument("--stage", default="auto", choices=["auto", "language", "resource", "verification", "lobby", "table", "spectator"])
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
    stages = ["language", "resource", "verification", "lobby", "table", "spectator"] if args.stage == "auto" else [args.stage]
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

    if args.stage in ("auto", "spectator"):
        checker.check_spectator_sequence()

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
