"""Stage 2 V3 Training: PerfectDou PTIE (Omniscient Critic + GAE/PPO) +
AlphaDou Value Factorization (p_win, Q_win, Q_loss) + DouZero+ Opponent Belief
Auxiliary Loss + Fictitious Self-Play League on the exact C++ rules engine.

Trains DDZNetV3 beyond DouZero across both unrevealed and revealed hands,
bottom-card tracking, bidding/robbing context, bombs, doubling, and springs.
"""

from __future__ import annotations

import argparse
import copy
import pathlib
import sys
import time

import numpy as np
import torch
import torch.nn.functional as F

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from distill_v3 import eval_v3_vs_douzero
from model import DDZNetV3, OmniscientCriticV3, load_douzero_teacher
from paths import default_checkpoints_dir, default_teachers_dir
from sim_env import SimPoolV3

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]
MASK64 = 0xFFFFFFFFFFFFFFFF
POLICY_TAU = 0.065


@torch.no_grad()
def eval_v3_vs_v3(
    cand_models: dict,
    base_models: dict,
    device: torch.device,
    deals: int = 200,
    seed: int = 20261215,
    batch_envs: int = 64,
    reveal_mode: int = 0,
):
    """Paired single-seat evaluation: 1x cand + 2x base vs 3x base."""
    for m in cand_models.values():
        m.eval()
    for m in base_models.values():
        m.eval()
    pool = SimPoolV3(n_envs=batch_envs, num_threads=8)
    tasks = [(d, d % 3, dep) for d in range(deals) for dep in range(2)]
    outcomes = {}

    for start in range(0, len(tasks), batch_envs):
        chunk = tasks[start : start + batch_envs]
        k = len(chunk)
        env_ids = np.arange(k, dtype=np.int32)
        s0 = np.array(
            [((0x0F1E2D3C4B5A6978 ^ (seed * 0x9E3779B97F4A7C15)) ^ ((d + 1) * 0xD6E8FEB86659FD93)) & MASK64 for d, _, _ in chunk],
            dtype=np.uint64,
        )
        s1 = np.array(
            [((0x8877665544332211 ^ (seed * 0xBF58476D1CE4E5B9)) ^ ((d + 1) * 0x9E3779B97F4A7C15)) & MASK64 for d, _, _ in chunk],
            dtype=np.uint64,
        )
        rm = np.full(k, reveal_mode, dtype=np.int32)
        bm = np.ones(k, dtype=np.int32)
        pool.reset_batch(env_ids, s0, s1, rm, bm)

        active = np.ones(k, dtype=bool)
        steps = np.zeros(k, dtype=np.int32)
        out = [None] * k

        while active.any():
            act_ids = np.where(active)[0].astype(np.int32)
            obs = pool.get_obs_v3_batch(act_ids, need_dz=False, need_oracle=False)
            chosen = np.zeros(len(act_ids), dtype=np.int32)

            groups = {(0, r): [] for r in (0, 1, 2)}
            groups.update({(1, r): [] for r in (0, 1, 2)})
            for li, ei in enumerate(act_ids):
                _, rot, dep = chunk[ei]
                which = 0 if (dep == 0 and int(obs["seats"][li]) == rot) else 1
                groups[(which, int(obs["roles"][li]))].append(li)

            for (which, role), lis in groups.items():
                if not lis:
                    continue
                model = cand_models[ROLE_NAMES[role]] if which == 0 else base_models[ROLE_NAMES[role]]
                arr = np.array(lis, dtype=np.int64)
                cards = torch.from_numpy(obs["cards"][arr]).to(device)
                z = torch.from_numpy(obs["z"][arr]).to(device)
                ctx = torch.from_numpy(obs["ctx"][arr]).to(device)
                bmask = torch.from_numpy(obs["belief_mask"][arr]).to(device)
                bknown = torch.from_numpy(obs["belief_known"][arr]).to(device)
                al = [int(obs["act_counts"][i]) for i in lis]
                ao = [int(obs["act_offsets"][i]) for i in lis]
                af = torch.from_numpy(
                    np.concatenate([obs["actions_v3"][o : o + ln] for o, ln in zip(ao, al)], axis=0)
                ).to(device)
                with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                    sb, ss, _, _ = model.encode_state(cards, z, ctx, bmask, bknown)
                    rep = torch.tensor(al, dtype=torch.long, device=device)
                    q = model.score_actions(
                        torch.repeat_interleave(sb, rep, dim=0),
                        torch.repeat_interleave(ss, rep, dim=0),
                        af,
                    )
                sc = DDZNetV3.decision_score(q.float())
                off = 0
                for li, ln in zip(lis, al):
                    chosen[li] = int(torch.argmax(sc[off : off + ln]).item())
                    off += ln

            done, ll_won, _, _, _, seat_deltas = pool.step_batch(act_ids, chosen, auto_double=False)
            for li, ei in enumerate(act_ids):
                steps[ei] += 1
                if done[li] or steps[ei] > 180:
                    active[ei] = False
                    out[ei] = (int(obs["landlords"][li]), bool(ll_won[li]), int(seat_deltas[li, chunk[ei][1]]))

        for i, (d, rot, dep) in enumerate(chunk):
            outcomes[(d, dep)] = out[i]

    pool.close()
    wc = wb = llc = llb = fmc = fmb = 0
    dc = db = 0.0
    for d in range(deals):
        rot = d % 3
        ll, w0, d0 = outcomes[(d, 0)]
        _, w1, d1 = outcomes[(d, 1)]
        cc = w0 if rot == ll else (not w0)
        cb = w1 if rot == ll else (not w1)
        wc += int(cc)
        wb += int(cb)
        dc += d0
        db += d1
        if rot == ll:
            llc += int(cc)
            llb += int(cb)
        else:
            fmc += int(cc)
            fmb += int(cb)
    return {
        "deals": deals,
        "w_cand": wc,
        "w_base": wb,
        "diff_pp": 100.0 * (wc - wb) / deals,
        "ll_c": llc,
        "ll_b": llb,
        "fm_c": fmc,
        "fm_b": fmb,
        "delta_diff": (dc - db) / deals,
    }


def _load_v3_bundle(path: pathlib.Path, device: torch.device) -> dict:
    sd = torch.load(str(path), map_location=device, weights_only=False)
    models = {}
    for r in ROLE_NAMES:
        m = DDZNetV3(r).to(device)
        m.load_state_dict(sd[r])
        models[r] = m
    return models


def _clone_cpu_sd(models: dict) -> dict:
    return {r: {k: v.detach().cpu().clone() for k, v in models[r].state_dict().items()} for r in ROLE_NAMES}


def train_rl_v3(args):
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    torch.backends.cudnn.benchmark = True
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    teachers_dir = pathlib.Path(args.teachers_dir) if args.teachers_dir else default_teachers_dir(args.workdir)
    ckpt_dir = pathlib.Path(args.ckpt_dir) if args.ckpt_dir else default_checkpoints_dir(args.workdir)
    init_ckpt = pathlib.Path(args.init_ckpt) if args.init_ckpt else (ckpt_dir / "ddz_v3_distill.pt")
    ckpt_dir.mkdir(parents=True, exist_ok=True)

    print(
        f"[rl-v3] device={device} init_ckpt={init_ckpt} envs={args.envs} "
        f"max_updates={args.max_updates} lr={args.lr} reveal_frac={args.reveal_frac}",
        flush=True,
    )

    students = _load_v3_bundle(init_ckpt, device)
    ref_students = _load_v3_bundle(init_ckpt, device)
    for m in ref_students.values():
        m.eval()
        for p in m.parameters():
            p.requires_grad_(False)

    # Historical opponent league slot on GPU (loaded from CPU snapshot pool when rotated)
    league_pool = [_clone_cpu_sd(students)]
    opp_models = _load_v3_bundle(init_ckpt, device)
    for m in opp_models.values():
        m.eval()
        for p in m.parameters():
            p.requires_grad_(False)

    teachers_wp = {r: load_douzero_teacher(str(teachers_dir / "douzero_WP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    for t in teachers_wp.values():
        for p in t.parameters():
            p.requires_grad_(False)

    critic = OmniscientCriticV3().to(device)
    critic_opt = torch.optim.AdamW(critic.parameters(), lr=8e-4, weight_decay=1e-4)

    actor_opts = {
        r: torch.optim.AdamW(students[r].parameters(), lr=args.lr, weight_decay=1e-4, betas=(0.9, 0.98))
        for r in ROLE_NAMES
    }
    actor_scheds = {
        r: torch.optim.lr_scheduler.CosineAnnealingLR(actor_opts[r], T_max=max(1, args.max_updates), eta_min=args.lr * 0.15)
        for r in ROLE_NAMES
    }
    scaler = torch.amp.GradScaler("cuda", init_scale=1024.0, enabled=device.type == "cuda")
    critic_scaler = torch.amp.GradScaler("cuda", init_scale=1024.0, enabled=device.type == "cuda")

    # Baseline measurements before RL updates
    base_dz0 = eval_v3_vs_douzero(ref_students, teachers_wp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
    base_dz1 = eval_v3_vs_douzero(ref_students, teachers_wp, device, deals=max(80, args.eval_deals // 2), seed=20261215, reveal_mode=1)
    print(
        f"[rl-v3] BASELINE vs DouZero_WP: normal={base_dz0['w_student']}/{base_dz0['deals']} ({base_dz0['diff_pp']:+.1f}pp, "
        f"LL {base_dz0['ll_s']}:{base_dz0['ll_t']} FM {base_dz0['fm_s']}:{base_dz0['fm_t']}, delta={base_dz0['delta_diff']:+.2f}) | "
        f"reveal={base_dz1['w_student']}/{base_dz1['deals']} ({base_dz1['diff_pp']:+.1f}pp) | "
        f"belief acc={base_dz0['belief_acc']:.1f}%",
        flush=True,
    )
    best_composite = base_dz0["diff_pp"] + 0.35 * base_dz1["diff_pp"] + 0.0  # vs_init = 0 at start
    # Seed best file with init if none exists so downstream always has a valid file
    best_path = ckpt_dir / "ddz_v3_rl.pt"

    pool = SimPoolV3(n_envs=args.envs, num_threads=args.threads)
    ep_done = np.ones(args.envs, dtype=bool)
    ep_meta = [None] * args.envs
    deals_started = 0
    updates = 0
    finished_episodes = []
    t_start = time.time()
    last_log = t_start

    def pick_policy_mix():
        # 0 = current student, 1 = league historical opponent, 2 = DouZero_WP teacher
        r = np.random.rand()
        if r < 0.50:
            return [0, 0, 0]
        if r < 0.78:
            st_seat = int(np.random.randint(3))
            if np.random.rand() < 0.5:
                return [0 if s == st_seat else 1 for s in range(3)]
            return [1 if s == st_seat else 0 for s in range(3)]
        st_seat = int(np.random.randint(3))
        if np.random.rand() < 0.5:
            return [0 if s == st_seat else 2 for s in range(3)]
        return [2 if s == st_seat else 0 for s in range(3)]

    def rotate_league_opponent():
        snap = league_pool[int(np.random.randint(len(league_pool)))]
        for r in ROLE_NAMES:
            opp_models[r].load_state_dict(snap[r])
            opp_models[r].eval()

    while updates < args.max_updates:
        # Reset completed environments in one parallel batch
        reset_ids = np.where(ep_done)[0].astype(np.int32)
        if len(reset_ids) > 0:
            n_r = len(reset_ids)
            s0s = np.empty(n_r, dtype=np.uint64)
            s1s = np.empty(n_r, dtype=np.uint64)
            rms = np.empty(n_r, dtype=np.int32)
            bms = np.zeros(n_r, dtype=np.int32)
            for j, e in enumerate(reset_ids):
                d = deals_started
                deals_started += 1
                s0s[j] = (0x2468ACE13579BDF0 ^ (args.seed * 0x9E3779B97F4A7C15 + (d + 1) * 0xD6E8FEB86659FD93)) & MASK64
                s1s[j] = (0xF0E1D2C3B4A59687 ^ (args.seed * 0xBF58476D1CE4E5B9 + (d + 1) * 0x94D049BB133111EB)) & MASK64
                rms[j] = 1 if np.random.rand() < args.reveal_frac else 0
            rcs = pool.reset_batch(reset_ids, s0s, s1s, rms, bms)
            for j, (e, rc) in enumerate(zip(reset_ids, rcs)):
                if rc == 0:
                    ep_done[e] = False
                    ep_meta[e] = {
                        "policies": pick_policy_mix(),
                        "revealed": bool(rms[j] == 1),
                        "traj": [],
                        "steps": 0,
                    }

        active_ids = np.where(~ep_done)[0].astype(np.int32)
        if len(active_ids) == 0:
            continue

        obs = pool.get_obs_v3_batch(active_ids, need_dz=True, need_oracle=True)
        chosen = np.zeros(len(active_ids), dtype=np.int32)
        old_logp = np.zeros(len(active_ids), dtype=np.float32)

        # Partition active envs by (policy_kind, role)
        st_groups = {0: [], 1: [], 2: []}
        opp_groups = {0: [], 1: [], 2: []}
        dz_groups = {0: [], 1: [], 2: []}
        for li, e in enumerate(active_ids):
            meta = ep_meta[e]
            seat = int(obs["seats"][li])
            role = int(obs["roles"][li])
            pol = meta["policies"][seat]
            if pol == 0:
                st_groups[role].append(li)
            elif pol == 1:
                opp_groups[role].append(li)
            else:
                dz_groups[role].append(li)

        # 1. Batched student actions with Boltzmann exploration + exact old_logp
        with torch.no_grad():
            for role in (0, 1, 2):
                lis = st_groups[role]
                if not lis:
                    continue
                model = students[ROLE_NAMES[role]]
                model.eval()
                arr = np.array(lis, dtype=np.int64)
                cards = torch.from_numpy(obs["cards"][arr]).to(device)
                z = torch.from_numpy(obs["z"][arr]).to(device)
                ctx = torch.from_numpy(obs["ctx"][arr]).to(device)
                bmask = torch.from_numpy(obs["belief_mask"][arr]).to(device)
                bknown = torch.from_numpy(obs["belief_known"][arr]).to(device)
                al = [int(obs["act_counts"][i]) for i in lis]
                ao = [int(obs["act_offsets"][i]) for i in lis]
                af = torch.from_numpy(
                    np.concatenate([obs["actions_v3"][o : o + ln] for o, ln in zip(ao, al)], axis=0)
                ).to(device)
                with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                    sb, ss, _, _ = model.encode_state(cards, z, ctx, bmask, bknown)
                    rep = torch.tensor(al, dtype=torch.long, device=device)
                    q = model.score_actions(
                        torch.repeat_interleave(sb, rep, dim=0),
                        torch.repeat_interleave(ss, rep, dim=0),
                        af,
                    )
                sc = DDZNetV3.decision_score(q.float()).cpu().numpy()
                off = 0
                for li, ln in zip(lis, al):
                    local = sc[off : off + ln]
                    off += ln
                    logits = (local - float(np.max(local))) / POLICY_TAU
                    ex = np.exp(np.clip(logits, -40.0, 0.0))
                    probs = ex / np.sum(ex)
                    if ln > 1:
                        # Exact on-policy Boltzmann sampling so old_logp matches the
                        # true behavior distribution with zero importance-sampling bias.
                        a = int(np.random.choice(ln, p=probs))
                    else:
                        a = 0
                    chosen[li] = a
                    old_logp[li] = float(np.log(max(probs[a], 1e-8)))

            # 2. Batched league historical opponent actions (greedy)
            for role in (0, 1, 2):
                lis = opp_groups[role]
                if not lis:
                    continue
                model = opp_models[ROLE_NAMES[role]]
                arr = np.array(lis, dtype=np.int64)
                cards = torch.from_numpy(obs["cards"][arr]).to(device)
                z = torch.from_numpy(obs["z"][arr]).to(device)
                ctx = torch.from_numpy(obs["ctx"][arr]).to(device)
                bmask = torch.from_numpy(obs["belief_mask"][arr]).to(device)
                bknown = torch.from_numpy(obs["belief_known"][arr]).to(device)
                al = [int(obs["act_counts"][i]) for i in lis]
                ao = [int(obs["act_offsets"][i]) for i in lis]
                af = torch.from_numpy(
                    np.concatenate([obs["actions_v3"][o : o + ln] for o, ln in zip(ao, al)], axis=0)
                ).to(device)
                with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                    sb, ss, _, _ = model.encode_state(cards, z, ctx, bmask, bknown)
                    rep = torch.tensor(al, dtype=torch.long, device=device)
                    q = model.score_actions(
                        torch.repeat_interleave(sb, rep, dim=0),
                        torch.repeat_interleave(ss, rep, dim=0),
                        af,
                    )
                sc = DDZNetV3.decision_score(q.float()).cpu().numpy()
                off = 0
                for li, ln in zip(lis, al):
                    chosen[li] = int(np.argmax(sc[off : off + ln]))
                    off += ln

            # 3. Batched DouZero_WP teacher opponent actions
            for role in (0, 1, 2):
                lis = dz_groups[role]
                if not lis:
                    continue
                arr = np.array(lis, dtype=np.int64)
                state_len = 319 if role == 0 else 430
                z_b = torch.from_numpy(obs["z"][arr]).to(device)
                xs_b = torch.from_numpy(obs["x_dz"][arr, :state_len]).to(device)
                al = [int(obs["act_counts"][i]) for i in lis]
                ao = [int(obs["act_offsets"][i]) for i in lis]
                rep = torch.tensor(al, dtype=torch.long, device=device)
                af = torch.from_numpy(
                    np.concatenate([obs["actions_dz"][o : o + ln] for o, ln in zip(ao, al)], axis=0)
                ).to(device)
                xin = torch.cat([torch.repeat_interleave(xs_b, rep, dim=0), af], dim=1)
                with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                    tv = teachers_wp[ROLE_NAMES[role]].forward_grouped(z_b, xin, rep).float().cpu().numpy()
                off = 0
                for li, ln in zip(lis, al):
                    chosen[li] = int(np.argmax(tv[off : off + ln]))
                    off += ln

        # Record trajectory transitions before stepping
        for li, e in enumerate(active_ids):
            meta = ep_meta[e]
            seat = int(obs["seats"][li])
            role = int(obs["roles"][li])
            ln = int(obs["act_counts"][li])
            o = int(obs["act_offsets"][li])
            was_st = meta["policies"][seat] == 0
            rec = {
                "seat": seat,
                "role": role,
                "was_student": was_st,
                "oracle": obs["oracle"][li].copy(),
                "ctx": obs["ctx"][li].copy(),
                "z_last": obs["z"][li, -1].copy(),
                "plays_gap": float(obs["plays_gap"][li]),
            }
            if was_st:
                rec["cards"] = obs["cards"][li].copy()
                rec["z"] = obs["z"][li].copy()
                rec["bmask"] = obs["belief_mask"][li].copy()
                rec["bknown"] = obs["belief_known"][li].copy()
                rec["btgt"] = obs["belief_target"][li].copy()
                rec["acts"] = obs["actions_v3"][o : o + ln].copy()
                rec["chosen"] = int(chosen[li])
                rec["old_logp"] = float(old_logp[li])
                rec["revealed_farmer"] = bool(meta["revealed"] and role != 0)
            meta["traj"].append(rec)

        done, ll_won, ll_delta, _, _, seat_deltas = pool.step_batch(active_ids, chosen, auto_double=True)
        for li, e in enumerate(active_ids):
            meta = ep_meta[e]
            meta["steps"] += 1
            if done[li]:
                meta["landlord_won"] = bool(ll_won[li])
                meta["seat_deltas"] = seat_deltas[li].copy()
                finished_episodes.append(meta)
                ep_meta[e] = None
                ep_done[e] = True
            elif meta["steps"] > 170:
                ep_meta[e] = None
                ep_done[e] = True

        if len(finished_episodes) < args.episodes_per_update:
            continue

        batch_eps = finished_episodes
        finished_episodes = []

        # ----- 1. Train PerfectDou PTIE Omniscient Critic on all trajectory steps -----
        all_ora, all_ctx, all_zl, all_ywin, all_r = [], [], [], [], []
        ep_slices = []
        cursor = 0
        for meta in batch_eps:
            traj = meta["traj"]
            if not traj:
                continue
            ll_w = meta["landlord_won"]
            sdeltas = meta["seat_deltas"]
            start_c = cursor
            for rec in traj:
                is_ll = rec["role"] == 0
                won = ll_w if is_ll else (not ll_w)
                # Normalize score to symmetric unit-stake scale (Landlord base=20, Farmer base=10)
                # matching Stage 1 ADP calibration so the Q-head experiences zero scale shock.
                denom = 20.0 if is_ll else 10.0
                r_norm = float(np.clip(sdeltas[rec["seat"]] / denom, -6.0, 6.0))
                all_ora.append(rec["oracle"])
                all_ctx.append(rec["ctx"])
                all_zl.append(rec["z_last"])
                all_ywin.append(1.0 if won else 0.0)
                all_r.append(r_norm)
                cursor += 1
            ep_slices.append((meta, start_c, cursor))

        if cursor < 64:
            continue

        ora_t = torch.from_numpy(np.stack(all_ora)).to(device)
        ctx_t = torch.from_numpy(np.stack(all_ctx)).to(device)
        zl_t = torch.from_numpy(np.stack(all_zl)).to(device)
        ywin_t = torch.tensor(all_ywin, dtype=torch.float32, device=device)
        r_t = torch.tensor(all_r, dtype=torch.float32, device=device)

        critic.train()
        c_perm = torch.randperm(cursor, device=device)
        c_loss_sum = 0.0
        c_steps = 0
        for s_i in range(0, cursor, 512):
            b = c_perm[s_i : s_i + 512]
            if b.numel() < 16:
                continue
            critic_opt.zero_grad(set_to_none=True)
            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                cv = critic(ora_t[b], ctx_t[b], zl_t[b])
            cv_f = cv.float()
            yb = ywin_t[b]
            rb = r_t[b]
            l_cw = F.binary_cross_entropy_with_logits(cv_f[:, 0], yb)
            w_m = yb > 0.5
            l_m = ~w_m
            l_cv = torch.zeros((), device=device)
            n_b = float(b.numel())
            if w_m.any():
                l_cv = l_cv + (float(w_m.sum().item()) / n_b) * F.smooth_l1_loss(cv_f[w_m, 1], rb[w_m], beta=1.5)
            if l_m.any():
                l_cv = l_cv + (float(l_m.sum().item()) / n_b) * F.smooth_l1_loss(cv_f[l_m, 2], rb[l_m], beta=1.5)
            closs = l_cw + 0.35 * l_cv
            critic_scaler.scale(closs).backward()
            critic_scaler.unscale_(critic_opt)
            torch.nn.utils.clip_grad_norm_(critic.parameters(), 1.5)
            critic_scaler.step(critic_opt)
            critic_scaler.update()
            c_loss_sum += float(closs.item())
            c_steps += 1

        # ----- 2. Critic-only warmup before updating actors -----
        if updates < args.critic_warmup:
            updates += 1
            if updates == 1 or updates % 10 == 0 or updates == args.critic_warmup:
                print(
                    f"[rl-v3] critic-warmup upd={updates}/{args.critic_warmup} deals={deals_started} "
                    f"c_loss={c_loss_sum/max(1,c_steps):.3f} elapsed={time.time()-t_start:.0f}s",
                    flush=True,
                )
            continue

        # ----- 3. Compute PTIE Omniscient Values & GAE / Advantage Targets -----
        critic.eval()
        with torch.no_grad(), torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
            cv_all = critic(ora_t, ctx_t, zl_t).float().cpu().numpy()
        pc_all = 1.0 / (1.0 + np.exp(-np.clip(cv_all[:, 0], -20.0, 20.0)))
        vc_win = cv_all[:, 1]
        vc_loss = cv_all[:, 2]

        beta_ptie = args.ptie_beta

        role_samples = {0: [], 1: [], 2: []}
        for meta, s_c, e_c in ep_slices:
            traj = meta["traj"]
            n_t = len(traj)
            for ti, rec in enumerate(traj):
                if not rec["was_student"]:
                    continue
                gi = s_c + ti
                y_w = all_ywin[gi]
                r_n = all_r[gi]
                v_cur = 2.0 * pc_all[gi] - 1.0

                if ti + 1 < n_t:
                    gn = s_c + ti + 1
                    nxt = traj[ti + 1]
                    same_camp = (nxt["role"] == 0) == (rec["role"] == 0)
                    p_nxt = pc_all[gn] if same_camp else (1.0 - pc_all[gn])
                    v_nxt = 2.0 * p_nxt - 1.0
                    # Unit-stake normalized score targets are symmetric across camps
                    rw_nxt = vc_win[gn] if same_camp else (-vc_loss[gn])
                    rl_nxt = vc_loss[gn] if same_camp else (-vc_win[gn])
                    # Oracle step-progress shaping (PerfectDou)
                    nxt_gap = nxt["plays_gap"] if same_camp else (-nxt["plays_gap"])
                    d_gap = float(np.clip(nxt_gap - rec["plays_gap"], -2.0, 2.0))
                else:
                    p_nxt = y_w
                    v_nxt = 2.0 * y_w - 1.0
                    rw_nxt = r_n
                    rl_nxt = r_n
                    d_gap = 0.0

                tgt_pw = (1.0 - beta_ptie) * y_w + beta_ptie * p_nxt
                tgt_rw = (1.0 - beta_ptie) * r_n + beta_ptie * float(np.clip(rw_nxt, 0.5, 6.0))
                tgt_rl = (1.0 - beta_ptie) * r_n + beta_ptie * float(np.clip(rl_nxt, -6.0, -0.5))

                # PTIE Advantage: low-variance omniscient TD gain + MC residual + oracle step progress
                mc_val = 2.0 * y_w - 1.0
                adv = 0.60 * (v_nxt - v_cur) + 0.40 * (mc_val - v_cur) + 0.05 * d_gap

                role_samples[rec["role"]].append((rec, y_w, tgt_pw, tgt_rw, tgt_rl, r_n, adv))

        # ----- 3. Update each role with AlphaDou + PTIE-PPO + Belief + Decaying KL Anchor -----
        progress = updates / max(1, args.max_updates)
        kl_w = args.kl_coef * (1.0 - 0.75 * progress)
        stat_str = []

        for role in (0, 1, 2):
            items = role_samples[role]
            if len(items) < 24:
                continue
            rname = ROLE_NAMES[role]
            model = students[rname]
            ref_m = ref_students[rname]
            opt = actor_opts[rname]
            sched = actor_scheds[rname]
            model.train()

            # Normalize advantages per role batch
            advs_raw = np.array([x[6] for x in items], dtype=np.float32)
            adv_std = float(np.std(advs_raw))
            advs_norm = (advs_raw - float(np.mean(advs_raw))) / max(adv_std, 1e-4)
            advs_norm = np.clip(advs_norm, -3.5, 3.5)

            n_take = min(len(items), args.batch_states)
            sel = np.random.choice(len(items), size=n_take, replace=False)
            opt.zero_grad(set_to_none=True)

            chunk_sz = args.micro_batch
            num_chunks = (n_take + chunk_sz - 1) // chunk_sz
            l_tot = l_al = l_pp = l_bl = 0.0

            for st in range(0, n_take, chunk_sz):
                sub_ids = sel[st : st + chunk_sz]
                sub = [items[i] for i in sub_ids]
                sub_adv = torch.tensor([advs_norm[i] for i in sub_ids], dtype=torch.float32, device=device)

                cards = torch.from_numpy(np.stack([x[0]["cards"] for x in sub])).to(device, non_blocking=True)
                z = torch.from_numpy(np.stack([x[0]["z"] for x in sub])).to(device, non_blocking=True)
                ctx = torch.from_numpy(np.stack([x[0]["ctx"] for x in sub])).to(device, non_blocking=True)
                bmask = torch.from_numpy(np.stack([x[0]["bmask"] for x in sub])).to(device, non_blocking=True)
                bknown = torch.from_numpy(np.stack([x[0]["bknown"] for x in sub])).to(device, non_blocking=True)
                btgt = torch.from_numpy(np.stack([x[0]["btgt"] for x in sub])).to(device, non_blocking=True)
                al = [x[0]["acts"].shape[0] for x in sub]
                a_flat = torch.from_numpy(np.concatenate([x[0]["acts"] for x in sub], axis=0)).to(device, non_blocking=True)

                y_win_hard = torch.tensor([x[1] for x in sub], dtype=torch.float32, device=device)
                tgt_pw = torch.tensor([x[2] for x in sub], dtype=torch.float32, device=device)
                tgt_rw = torch.tensor([x[3] for x in sub], dtype=torch.float32, device=device)
                tgt_rl = torch.tensor([x[4] for x in sub], dtype=torch.float32, device=device)
                r_raw = torch.tensor([x[5] for x in sub], dtype=torch.float32, device=device)
                old_lp = torch.tensor([x[0]["old_logp"] for x in sub], dtype=torch.float32, device=device)
                unrev_mask = torch.tensor(
                    [0.0 if x[0]["revealed_farmer"] else 1.0 for x in sub], dtype=torch.float32, device=device
                )

                with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                    sb, ss, blog, _ = model.encode_state(cards, z, ctx, bmask, bknown)
                    rep = torch.tensor(al, dtype=torch.long, device=device)
                    q = model.score_actions(
                        torch.repeat_interleave(sb, rep, dim=0),
                        torch.repeat_interleave(ss, rep, dim=0),
                        a_flat,
                    )

                q_f = q.float()
                blog_f = blog.float()

                # Gather chosen actions
                bsz = len(sub)
                max_a = max(al)
                chosen_flat = []
                row_idx, col_idx = [], []
                off = 0
                for bi, (ln, x) in enumerate(zip(al, sub)):
                    chosen_flat.append(off + x[0]["chosen"])
                    row_idx.extend([bi] * ln)
                    col_idx.extend(range(ln))
                    off += ln
                chosen_idx_t = torch.tensor(chosen_flat, dtype=torch.long, device=device)
                qc = q_f[chosen_idx_t]

                # A. AlphaDou Factorized Value Calibration (kept gentle so single-action MC
                # regression never overwhelms multi-action PTIE-PPO policy ranking)
                l_win = F.binary_cross_entropy_with_logits(qc[:, 0], tgt_pw)
                w_m = y_win_hard > 0.5
                l_m = ~w_m
                l_qfac = torch.zeros((), device=device)
                if w_m.any():
                    l_qfac = l_qfac + (float(w_m.sum().item()) / bsz) * F.smooth_l1_loss(qc[w_m, 1], tgt_rw[w_m], beta=1.0)
                if l_m.any():
                    l_qfac = l_qfac + (float(l_m.sum().item()) / bsz) * F.smooth_l1_loss(qc[l_m, 2], tgt_rl[l_m], beta=1.0)
                pw_c = torch.sigmoid(qc[:, 0])
                ev_c = pw_c * qc[:, 1] + (1.0 - pw_c) * qc[:, 2]
                l_ev = F.smooth_l1_loss(ev_c, r_raw, beta=1.0)
                loss_alphadou = 0.40 * l_win + 0.18 * l_qfac + 0.10 * l_ev

                # B. PerfectDou PTIE Clipped PPO Policy Loss across all legal actions
                r_t2 = torch.tensor(row_idx, dtype=torch.long, device=device)
                c_t2 = torch.tensor(col_idx, dtype=torch.long, device=device)
                valid_2d = torch.zeros((bsz, max_a), dtype=torch.bool, device=device)
                valid_2d[r_t2, c_t2] = True
                sc_all = DDZNetV3.decision_score(q_f)
                sc_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
                sc_2d[r_t2, c_t2] = sc_all
                log_pi_2d = F.log_softmax(sc_2d / POLICY_TAU, dim=-1)
                chosen_col = torch.tensor([x[0]["chosen"] for x in sub], dtype=torch.long, device=device)
                new_lp = log_pi_2d.gather(1, chosen_col.unsqueeze(1)).squeeze(1)

                multi_m = torch.tensor([1.0 if ln > 1 else 0.0 for ln in al], dtype=torch.float32, device=device)
                ratio = torch.exp(torch.clamp(new_lp - old_lp, -4.0, 4.0))
                s1 = ratio * sub_adv
                s2 = torch.clamp(ratio, 1.0 - args.ppo_clip, 1.0 + args.ppo_clip) * sub_adv
                loss_ppo = -(torch.minimum(s1, s2) * multi_m).sum() / multi_m.sum().clamp_min(1.0)

                # Entropy bonus (tiny, keeps exploration healthy)
                pi_2d = log_pi_2d.exp()
                ent = -torch.where(valid_2d, pi_2d * log_pi_2d, torch.zeros_like(pi_2d)).sum(dim=-1)
                ent_mean = (ent * multi_m).sum() / multi_m.sum().clamp_min(1.0)

                # C. DouZero+ Auxiliary Opponent Belief Loss
                unk = 1.0 - bmask
                loss_bel = (F.binary_cross_entropy_with_logits(blog_f, btgt, reduction="none") * unk).sum() / unk.sum().clamp_min(1.0)

                # D. Decaying KL anchor to Stage 1 ref ONLY on unrevealed states
                loss_kl = torch.zeros((), device=device)
                anchor_m = unrev_mask * multi_m
                if kl_w > 0.0 and anchor_m.sum().item() > 0:
                    with torch.no_grad(), torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                        rsb, rss, _, _ = ref_m.encode_state(cards, z, ctx, bmask, bknown)
                        rq = ref_m.score_actions(
                            torch.repeat_interleave(rsb, rep, dim=0),
                            torch.repeat_interleave(rss, rep, dim=0),
                            a_flat,
                        )
                    rsc_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
                    rsc_2d[r_t2, c_t2] = DDZNetV3.decision_score(rq.float())
                    log_ref = F.log_softmax(rsc_2d / POLICY_TAU, dim=-1)
                    p_ref = log_ref.exp()
                    kl_vec = torch.where(valid_2d, p_ref * (log_ref - log_pi_2d), torch.zeros_like(p_ref)).sum(dim=-1)
                    loss_kl = (kl_vec * anchor_m).sum() / anchor_m.sum().clamp_min(1.0)

                loss = loss_alphadou + args.ppo_coef * loss_ppo - args.ent_coef * ent_mean + 0.65 * loss_bel + kl_w * loss_kl
                scaler.scale(loss / num_chunks).backward()
                l_tot += float(loss.item())
                l_al += float(loss_alphadou.item())
                l_pp += float(loss_ppo.item())
                l_bl += float(loss_bel.item())

            scaler.unscale_(opt)
            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            old_sc = scaler.get_scale()
            scaler.step(opt)
            scaler.update()
            if scaler.get_scale() >= old_sc:
                sched.step()
            d = max(1, num_chunks)
            rtag = "LL" if role == 0 else ("LD" if role == 1 else "LU")
            stat_str.append(f"{rtag}:{l_tot/d:.3f}(al={l_al/d:.2f},ppo={l_pp/d:+.2f},bel={l_bl/d:.2f})")

        updates += 1
        if updates % 25 == 0:
            rotate_league_opponent()

        if updates == 1 or updates % args.log_every == 0:
            print(
                f"[rl-v3] upd={updates}/{args.max_updates} deals={deals_started} "
                f"c_loss={c_loss_sum/max(1,c_steps):.3f} kl_w={kl_w:.3f} "
                f"{' '.join(stat_str)} elapsed={time.time()-t_start:.0f}s",
                flush=True,
            )

        if updates % args.eval_every == 0 or updates == args.max_updates:
            ev_dz0 = eval_v3_vs_douzero(students, teachers_wp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
            ev_dz1 = eval_v3_vs_douzero(students, teachers_wp, device, deals=max(80, args.eval_deals // 2), seed=20261215, reveal_mode=1)
            ev_init = eval_v3_vs_v3(students, ref_students, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
            print(
                f"[rl-v3-eval] upd={updates} vs DouZero_WP: {ev_dz0['w_student']}/{ev_dz0['deals']} ({ev_dz0['diff_pp']:+.1f}pp, "
                f"LL {ev_dz0['ll_s']}:{ev_dz0['ll_t']} FM {ev_dz0['fm_s']}:{ev_dz0['fm_t']}, delta={ev_dz0['delta_diff']:+.2f}) | "
                f"reveal: {ev_dz1['w_student']}/{ev_dz1['deals']} ({ev_dz1['diff_pp']:+.1f}pp) | "
                f"vs Stage1: {ev_init['w_cand']}/{ev_init['deals']} ({ev_init['diff_pp']:+.1f}pp, delta={ev_init['delta_diff']:+.2f}) | "
                f"bel_acc={ev_dz0['belief_acc']:.1f}%",
                flush=True,
            )

            # Add strong snapshot to historical league (keep max 6)
            if ev_dz0["diff_pp"] >= base_dz0["diff_pp"] - 1.5:
                league_pool.append(_clone_cpu_sd(students))
                if len(league_pool) > 6:
                    league_pool.pop(1)  # keep index 0 (initial distilled anchor)

            payload = {r: students[r].state_dict() for r in ROLE_NAMES}
            payload["meta"] = {"updates": updates, "eval_dz0": ev_dz0, "eval_dz1": ev_dz1, "eval_init": ev_init, "arch": "DDZNetV3"}
            torch.save(payload, ckpt_dir / "ddz_v3_rl_latest.pt")

            comp = ev_dz0["diff_pp"] + 0.35 * ev_dz1["diff_pp"] + 0.65 * ev_init["diff_pp"]
            if ev_dz0["diff_pp"] >= base_dz0["diff_pp"] - 1.0 and comp > best_composite:
                best_composite = comp
                torch.save(payload, best_path)
                print(f"[rl-v3-eval] NEW BEST saved -> {best_path} (comp={comp:+.2f})", flush=True)

        now = time.time()
        if now - last_log > 60:
            last_log = now
            print(f"[rl-v3] heartbeat upd={updates}/{args.max_updates} deals={deals_started} elapsed={now-t_start:.0f}s", flush=True)

    pool.close()
    if not best_path.is_file():
        payload = {r: ref_students[r].state_dict() for r in ROLE_NAMES}
        payload["meta"] = {"updates": 0, "note": "fallback to stage1 best", "arch": "DDZNetV3"}
        torch.save(payload, best_path)
    print(f"[rl-v3] DONE best_composite={best_composite:+.2f} saved={best_path} elapsed={time.time()-t_start:.0f}s", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", type=str, default=None)
    ap.add_argument("--teachers-dir", type=str, default=None)
    ap.add_argument("--ckpt-dir", type=str, default=None)
    ap.add_argument("--init-ckpt", type=str, default=None)
    ap.add_argument("--envs", type=int, default=192)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--episodes-per-update", type=int, default=64)
    ap.add_argument("--batch-states", type=int, default=768)
    ap.add_argument("--micro-batch", type=int, default=128)
    ap.add_argument("--max-updates", type=int, default=1400)
    ap.add_argument("--lr", type=float, default=4.5e-5)
    ap.add_argument("--kl-coef", type=float, default=0.12)
    ap.add_argument("--ppo-coef", type=float, default=1.0)
    ap.add_argument("--ppo-clip", type=float, default=0.15)
    ap.add_argument("--ent-coef", type=float, default=0.003)
    ap.add_argument("--ptie-beta", type=float, default=0.40)
    ap.add_argument("--critic-warmup", type=int, default=45)
    ap.add_argument("--reveal-frac", type=float, default=0.25)
    ap.add_argument("--explore-prob", type=float, default=1.0)
    ap.add_argument("--log-every", type=int, default=25)
    ap.add_argument("--eval-every", type=int, default=150)
    ap.add_argument("--eval-deals", type=int, default=200)
    ap.add_argument("--seed", type=int, default=3033)
    train_rl_v3(ap.parse_args())
