"""Verify native C++ sim_bridge features against kwai/DouZero reference, then run
the Step-2 Teacher Sanity Gate: DouZero WP/ADP (200 paired deals vs C++ ADVANCED).
"""

from __future__ import annotations

import argparse
import pathlib
import sys
from collections import Counter

import numpy as np
import torch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from model import load_douzero_teacher
from paths import default_teachers_dir
from sim_env import SimPool


# ---------------------------------------------------------------------------
# Independent Python reference of DouZero env.py (with rank indices 0..12 + jokers)
# ---------------------------------------------------------------------------
def _cards2array_reference(rank_list):
    """rank_list: list of rank indices 0..12 (3..2), 13 (BJ), 14 (RJ)."""
    out = np.zeros(54, dtype=np.float32)
    counts = Counter(rank_list)
    for rank, count in counts.items():
        if rank < 13:
            c = min(4, count)
            out[rank * 4 : rank * 4 + c] = 1.0
        elif rank == 13:
            out[52] = 1.0
        elif rank == 14:
            out[53] = 1.0
    return out


def _one_hot(num_left, max_num):
    arr = np.zeros(max_num, dtype=np.float32)
    arr[max(0, min(max_num - 1, num_left - 1))] = 1.0
    return arr


def _bomb_one_hot(bomb_num):
    arr = np.zeros(15, dtype=np.float32)
    arr[min(14, max(0, bomb_num))] = 1.0
    return arr


def decode_raw_cards(raw_codes):
    return [c // 5 for c in raw_codes]  # rank index 0..14


def reference_douzero_features(raw: dict, seat: int):
    L = raw["landlord_seat"]
    role = 0 if seat == L else (1 if seat == (L + 1) % 3 else 2)
    L_down = (L + 1) % 3
    L_up = (L + 2) % 3
    mate = L_up if role == 1 else L_down

    my_hand = decode_raw_cards(raw["hands"][seat])
    other_cards = []
    for s in range(3):
        if s != seat:
            other_cards += decode_raw_cards(raw["hands"][s])

    played = {s: [] for s in range(3)}
    last_move_dict = {s: [] for s in range(3)}
    seq = []
    for rec_seat, typ, cards in raw["records"]:
        rk = decode_raw_cards(cards)
        if typ == 1:
            played[rec_seat] += rk
            last_move_dict[rec_seat] = list(rk)
            seq.append(rk)
        else:
            last_move_dict[rec_seat] = []
            seq.append([])

    last_move = []
    if seq:
        if len(seq[-1]) == 0:
            last_move = seq[-2] if len(seq) >= 2 else []
        else:
            last_move = seq[-1]

    # z: last 15 left padded, 5 x 162
    seq15 = seq[-15:]
    pad = 15 - len(seq15)
    seq15 = [[]] * pad + seq15
    z = np.stack([_cards2array_reference(m) for m in seq15], axis=0).reshape(5, 162)

    my_arr = _cards2array_reference(my_hand)
    other_arr = _cards2array_reference(other_cards)
    last_arr = _cards2array_reference(last_move)
    bombs = _bomb_one_hot(raw["bomb_count"])

    if role == 0:
        parts = [
            my_arr,
            other_arr,
            last_arr,
            _cards2array_reference(played[L_up]),
            _cards2array_reference(played[L_down]),
            _one_hot(len(raw["hands"][L_up]), 17),
            _one_hot(len(raw["hands"][L_down]), 17),
            bombs,
        ]
    else:
        parts = [
            my_arr,
            other_arr,
            _cards2array_reference(played[L]),
            _cards2array_reference(played[mate]),
            last_arr,
            _cards2array_reference(last_move_dict[L]),
            _cards2array_reference(last_move_dict[mate]),
            _one_hot(len(raw["hands"][L]), 20),
            _one_hot(len(raw["hands"][mate]), 17),
            bombs,
        ]
    x = np.concatenate(parts).astype(np.float32)
    return role, z, x


def verify_features(n_states=500, seed=12345):
    pool = SimPool(1)
    max_z_err = 0.0
    max_x_err = 0.0
    checked = 0
    dealt = 0
    while checked < n_states and dealt < 2000:
        dealt += 1
        rc = pool.reset(0, seed + dealt * 17, seed ^ (dealt * 131), 0)
        if rc != 0:
            raise RuntimeError(f"reset failed rc={rc}")
        done = False
        steps = 0
        while not done and steps < 80:
            obs = pool.get_obs(0)
            raw = pool.get_raw_state(0)
            role, z_ref, x_ref = reference_douzero_features(raw, obs["seat"])
            assert role == obs["role"], f"role mismatch {role} vs {obs['role']}"
            n_ref = x_ref.shape[0]
            assert obs["x_dz"].shape[0] == 484
            x_tail = float(np.max(np.abs(obs["x_dz"][n_ref:]))) if n_ref < 484 else 0.0
            assert x_tail == 0.0, f"x_dz tail not zero: {x_tail}"
            z_err = float(np.max(np.abs(z_ref - obs["z"])))
            x_err = float(np.max(np.abs(x_ref - obs["x_dz"][:n_ref])))
            max_z_err = max(max_z_err, z_err)
            max_x_err = max(max_x_err, x_err)
            if z_err > 1e-6 or x_err > 1e-6:
                raise AssertionError(
                    f"parity failed at deal={dealt} step={steps} role={role}: z_err={z_err} x_err={x_err}"
                )
            # verify action encoding matches legal actions count > 0
            assert obs["actions_dz"].shape[0] >= 1
            checked += 1
            action = int(np.random.randint(obs["actions_dz"].shape[0]))
            done, _, _, _ = pool.step(0, action)
            steps += 1
    pool.close()
    print(f"[parity] checked {checked} states across {dealt} deals: max_z_err={max_z_err:.2e} max_x_err={max_x_err:.2e}")
    assert checked >= n_states


def evaluate_teacher_vs_advanced(model_dir: str, deals=200, seed=20261215, batch_envs=32):
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    models = {
        "landlord": load_douzero_teacher(str(pathlib.Path(model_dir) / "landlord.ckpt"), device, "landlord"),
        "landlord_down": load_douzero_teacher(str(pathlib.Path(model_dir) / "landlord_down.ckpt"), device, "landlord_down"),
        "landlord_up": load_douzero_teacher(str(pathlib.Path(model_dir) / "landlord_up.ckpt"), device, "landlord_up"),
    }
    role_names = ["landlord", "landlord_down", "landlord_up"]
    pool = SimPool(batch_envs)

    def play_deal_pair(deal_idx, rotating_seat):
        # Deploy 0: teacher at rotating_seat, ADVANCED elsewhere
        # Deploy 1: ADVANCED everywhere
        results = []
        for deploy in range(2):
            seed0 = 0x0F1E2D3C4B5A6978 ^ ((deal_idx + 1) * 0xD6E8FEB86659FD93)
            seed1 = 0x8877665544332211 ^ ((deal_idx + 1) * 0x9E3779B97F4A7C15)
            rc = pool.reset(0, seed0, seed1, 0)
            if rc != 0:
                raise RuntimeError(f"reset failed rc={rc}")
            done = False
            won = False
            delta = 0
            step = 0
            while not done and step < 500:
                obs = pool.get_obs(0)
                seat = obs["seat"]
                if deploy == 0 and seat == rotating_seat:
                    role = obs["role"]
                    z = torch.from_numpy(obs["z"]).unsqueeze(0).to(device)
                    if role == 0:
                        x = torch.from_numpy(obs["x_dz"][:319]).unsqueeze(0).to(device)
                    else:
                        x = torch.from_numpy(obs["x_dz"][:430]).unsqueeze(0).to(device)
                    a = torch.from_numpy(obs["actions_dz"]).to(device)
                    with torch.no_grad():
                        values = models[role_names[role]].forward(z, torch.cat([x.expand(a.size(0), -1), a], dim=-1), return_value=True)["values"]
                    action = int(torch.argmax(values.squeeze(-1)).item())
                else:
                    action = pool.bot_action(0, 1, 1000 + deal_idx * 31 + step * 17)
                done, landlord_won, landlord_delta, bombs = pool.step(0, action)
                won = landlord_won
                delta = landlord_delta
                step += 1
            results.append((seat_was_landlord := (rotating_seat == obs["landlord_seat"]), won, delta, obs["landlord_seat"]))
        return results

    # Run sequential for simplicity first (or parallel envs)
    wins_t = 0
    wins_a = 0
    only_t = 0
    only_a = 0
    both_w = 0
    both_l = 0
    ll_t = [0, 0]
    ll_a = [0, 0]
    fm_t = [0, 0]
    fm_a = [0, 0]
    # vectorized parallel
    state = [{"deal": d, "rot": d % 3, "deploy": 0, "active": False} for d in range(deals) for _ in range(2)]
    # simpler sequential loop using env 0 (or parallel over env)
    # Let's use parallel over env_idx = 0..batch_envs-1 per (deal, deploy)
    tasks = []
    for d in range(deals):
        for dep in range(2):
            tasks.append((d, d % 3, dep))

    # Process in batches of batch_envs
    outcomes = {}
    for start in range(0, len(tasks), batch_envs):
        chunk = tasks[start : start + batch_envs]
        for i, (d, rot, dep) in enumerate(chunk):
            seed0 = 0x0F1E2D3C4B5A6978 ^ ((d + 1) * 0xD6E8FEB86659FD93)
            seed1 = 0x8877665544332211 ^ ((d + 1) * 0x9E3779B97F4A7C15)
            rc = pool.reset(i, seed0, seed1, 0)
            if rc != 0:
                raise RuntimeError(f"reset failed rc={rc}")
        active = [True] * len(chunk)
        steps = [0] * len(chunk)
        out = [None] * len(chunk)
        while any(active):
            for i, (d, rot, dep) in enumerate(chunk):
                if not active[i]:
                    continue
                obs = pool.get_obs(i)
                seat = obs["seat"]
                if dep == 0 and seat == rot:
                    role = obs["role"]
                    z = torch.from_numpy(obs["z"]).unsqueeze(0).to(device)
                    x = torch.from_numpy(obs["x_dz"][: 319 if role == 0 else 430]).unsqueeze(0).to(device)
                    a = torch.from_numpy(obs["actions_dz"]).to(device)
                    with torch.no_grad():
                        x_in = torch.cat([x.expand(a.size(0), -1), a], dim=-1)
                        values = models[role_names[role]].forward(z, x_in, return_value=True)["values"]
                    action = int(torch.argmax(values.squeeze(-1)).item())
                else:
                    action = pool.bot_action(i, 1, 1000 + d * 31 + steps[i] * 17 + len(chunk))
                done, landlord_won, landlord_delta, bombs = pool.step(i, action)
                steps[i] += 1
                if done:
                    active[i] = False
                    out[i] = (obs["landlord_seat"], landlord_won, landlord_delta)
        for i, (d, rot, dep) in enumerate(chunk):
            outcomes[(d, dep)] = out[i]
    pool.close()

    for d in range(deals):
        rot = d % 3
        ll_seat, ll_won_t, delta_t = outcomes[(d, 0)]
        _, ll_won_a, delta_a = outcomes[(d, 1)]
        if rot == ll_seat:
            camp_t = ll_won_t
            camp_a = ll_won_a
            ll_t[1] += int(camp_t); ll_t[0] += 1
            ll_a[1] += int(camp_a); ll_a[0] += 1
        else:
            camp_t = not ll_won_t
            camp_a = not ll_won_a
            fm_t[1] += int(camp_t); fm_t[0] += 1
            fm_a[1] += int(camp_a); fm_a[0] += 1
        wins_t += int(camp_t)
        wins_a += int(camp_a)
        if camp_t and not camp_a: only_t += 1
        elif not camp_t and camp_a: only_a += 1
        elif camp_t and camp_a: both_w += 1
        else: both_l += 1

    # exact two-sided McNemar
    from math import comb
    n = only_t + only_a
    if n == 0:
        p = 1.0
    else:
        tail = sum(comb(n, k) for k in range(0, min(only_t, only_a) + 1)) / (2 ** n)
        p = min(1.0, 2 * tail)
    print(f"[teacher-vs-A] deals={deals} teacher={wins_t}/{deals} ({100*wins_t/deals:.1f}%) "
          f"A={wins_a}/{deals} ({100*wins_a/deals:.1f}%) diff={100*(wins_t-wins_a)/deals:+.1f}pp "
          f"only_T={only_t} only_A={only_a} p={p:.6f}")
    print(f"[teacher-vs-A] landlord {ll_t[1]}/{ll_t[0]} vs {ll_a[1]}/{ll_a[0]}; "
          f"farmer {fm_t[1]}/{fm_t[0]} vs {fm_a[1]}/{fm_a[0]}")
    return wins_t, wins_a, p


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Verify sim_bridge feature parity and DouZero teacher sanity gate.")
    ap.add_argument("--workdir", type=str, default=None, help="Training workdir (or DDZ_AI_WORKDIR env)")
    ap.add_argument("--teachers-dir", type=str, default=None, help="Directory holding douzero_WP/ and douzero_ADP/")
    ap.add_argument("--states", type=int, default=500, help="Number of states for C++ vs Python feature parity")
    ap.add_argument("--deals", type=int, default=200, help="Number of paired deals for teacher vs ADVANCED gate")
    ap.add_argument("--seed", type=int, default=20261215)
    ap.add_argument("--skip-teacher", action="store_true", help="Only run C++ vs Python feature parity check")
    args = ap.parse_args()

    verify_features(n_states=args.states)
    if not args.skip_teacher:
        teacher_root = pathlib.Path(args.teachers_dir) if args.teachers_dir else default_teachers_dir(args.workdir)
        for kind in ["douzero_WP", "douzero_ADP"]:
            evaluate_teacher_vs_advanced(str(teacher_root / kind), deals=args.deals, seed=args.seed)
