"""Stage 2 V5 Training: Score-Aware PerfectDou PTIE (Omniscient Critic + Multi-Step
GAE / PPO) + AlphaDou Value Factorization (p_win, Q_win, Q_loss) + DreamerV3 Symlog
Value Loss + DouZero+ Opponent Belief Auxiliary Loss + FPDou Alternating Camp
Fictitious Self-Play League on the exact C++ rules engine.

Trains DDZNetV3 beyond both DouZero_WP and DouZero_ADP on BOTH win rate and
expected beans (bombs, rockets, springs, anti-springs, revealed & unrevealed hands).
"""

from __future__ import annotations

import argparse
import pathlib
import sys
import time

import numpy as np
import torch
import torch.nn.functional as F

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from distill_v3 import eval_v3_vs_douzero
from model import DDZNetV3, OmniscientCriticV3, load_douzero_teacher, symlog
from paths import default_checkpoints_dir, default_teachers_dir
from sim_env import SimPoolV3

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]
MASK64 = 0xFFFFFFFFFFFFFFFF
POLICY_TAU = 0.065


def _symlog_np(x: float) -> float:
    return float(np.sign(x) * np.log1p(abs(x)))


def _critic_utility_np(pw: float, vw: float, vl: float) -> float:
    ev = pw * vw + (1.0 - pw) * vl
    return (2.0 * pw - 1.0) + 0.32 * _symlog_np(ev)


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


def _clone_role_cpu(model: DDZNetV3) -> dict:
    return {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}


def _symlog_smooth_l1(pred: torch.Tensor, target: torch.Tensor, beta: float = 0.25) -> torch.Tensor:
    return F.smooth_l1_loss(symlog(pred), symlog(target), beta=beta)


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
        f"[rl-v5] device={device} init_ckpt={init_ckpt} envs={args.envs} "
        f"max_updates={args.max_updates} lr={args.lr} gae_lam={args.gae_lam} "
        f"alt_period={args.alt_period} reveal_frac={args.reveal_frac}",
        flush=True,
    )

    students = _load_v3_bundle(init_ckpt, device)
    ref_students = _load_v3_bundle(init_ckpt, device)
    for m in ref_students.values():
        m.eval()
        for p in m.parameters():
            p.requires_grad_(False)

    # Historical Fictitious Play league pool (CPU snapshots rotated into GPU opp_models)
    league_pool = [_clone_cpu_sd(students)]
    opp_models = _load_v3_bundle(init_ckpt, device)
    for m in opp_models.values():
        m.eval()
        for p in m.parameters():
            p.requires_grad_(False)

    teachers_wp = {r: load_douzero_teacher(str(teachers_dir / "douzero_WP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    teachers_adp = {r: load_douzero_teacher(str(teachers_dir / "douzero_ADP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    for t in list(teachers_wp.values()) + list(teachers_adp.values()):
        for p in t.parameters():
            p.requires_grad_(False)

    critic = OmniscientCriticV3().to(device)
    critic_opt = torch.optim.AdamW(critic.parameters(), lr=8e-4, weight_decay=1e-4)

    # Each role trains in half of the post-warmup updates under alternating FPDou schedule
    actor_updates_total = max(1, (args.max_updates - args.critic_warmup) // 2 + 1)
    actor_opts = {
        r: torch.optim.AdamW(students[r].parameters(), lr=args.lr, weight_decay=1e-4, betas=(0.9, 0.98))
        for r in ROLE_NAMES
    }
    actor_scheds = {
        r: torch.optim.lr_scheduler.CosineAnnealingLR(
            actor_opts[r], T_max=max(1, actor_updates_total), eta_min=args.lr * 0.15
        )
        for r in ROLE_NAMES
    }
    scaler = torch.amp.GradScaler("cuda", init_scale=1024.0, enabled=device.type == "cuda")
    critic_scaler = torch.amp.GradScaler("cuda", init_scale=1024.0, enabled=device.type == "cuda")

    # Baseline measurements before RL updates
    base_wp = eval_v3_vs_douzero(ref_students, teachers_wp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
    base_adp = eval_v3_vs_douzero(ref_students, teachers_adp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
    base_rev = eval_v3_vs_douzero(ref_students, teachers_wp, device, deals=max(80, args.eval_deals // 2), seed=20261215, reveal_mode=1)
    print(
        f"[rl-v5] BASELINE vs WP: {base_wp['w_student']}/{base_wp['deals']} ({base_wp['diff_pp']:+.1f}pp, "
        f"LL {base_wp['ll_s']}:{base_wp['ll_t']} FM {base_wp['fm_s']}:{base_wp['fm_t']}, d={base_wp['delta_diff']:+.1f}) | "
        f"vs ADP: {base_adp['w_student']}/{base_adp['deals']} ({base_adp['diff_pp']:+.1f}pp, "
        f"LL {base_adp['ll_s']}:{base_adp['ll_t']} FM {base_adp['fm_s']}:{base_adp['fm_t']}, d={base_adp['delta_diff']:+.1f}) | "
        f"rev={base_rev['diff_pp']:+.1f}pp bel={base_wp['belief_acc']:.1f}%",
        flush=True,
    )

    def camp_scores(ev_wp: dict, ev_adp: dict, ev_rev: dict, ev_init: dict):
        # Independent per-camp metrics (LL and Farmers) combining WP, ADP, reveal, Stage1, and bean EV
        ll_wp = ev_wp["ll_s"] - ev_wp["ll_t"]
        ll_adp = ev_adp["ll_s"] - ev_adp["ll_t"]
        ll_rev = ev_rev["ll_s"] - ev_rev["ll_t"]
        ll_in = ev_init["ll_c"] - ev_init["ll_b"]
        ll_sc = ll_wp + ll_adp + 0.5 * ll_rev + 0.8 * ll_in + 0.08 * ev_adp["delta_diff"]

        fm_wp = ev_wp["fm_s"] - ev_wp["fm_t"]
        fm_adp = ev_adp["fm_s"] - ev_adp["fm_t"]
        fm_rev = ev_rev["fm_s"] - ev_rev["fm_t"]
        fm_in = ev_init["fm_c"] - ev_init["fm_b"]
        fm_sc = fm_wp + fm_adp + 0.6 * fm_rev + 0.8 * fm_in + 0.08 * ev_adp["delta_diff"]
        return ll_sc, fm_sc

    zero_init = {"ll_c": 0, "ll_b": 0, "fm_c": 0, "fm_b": 0, "diff_pp": 0.0, "delta_diff": 0.0}
    best_ll_score, best_fm_score = camp_scores(base_wp, base_adp, base_rev, zero_init)
    best_ll_sd = _clone_role_cpu(students["landlord"])
    best_fm_sd = {
        "landlord_down": _clone_role_cpu(students["landlord_down"]),
        "landlord_up": _clone_role_cpu(students["landlord_up"]),
    }
    best_path = ckpt_dir / args.out_name

    def save_assembled_best(meta_info: dict):
        payload = {
            "landlord": best_ll_sd,
            "landlord_down": best_fm_sd["landlord_down"],
            "landlord_up": best_fm_sd["landlord_up"],
            "meta": meta_info,
        }
        torch.save(payload, best_path)

    pool = SimPoolV3(n_envs=args.envs, num_threads=args.threads)
    ep_done = np.ones(args.envs, dtype=bool)
    ep_meta = [None] * args.envs
    deals_started = 0
    updates = 0
    finished_episodes = []
    t_start = time.time()
    last_log = t_start

    def current_active_camp(upd_idx: int) -> str:
        # FPDou alternating 2-player zero-sum camp updates:
        # start with FARMERS (historically under-trained by RL), then alternate with LANDLORD.
        if upd_idx < args.critic_warmup:
            return "both"
        cycle = ((upd_idx - args.critic_warmup) // max(1, args.alt_period)) % 2
        return "farmers" if cycle == 0 else "landlord"

    def pick_opp_kind() -> int:
        # Opposing camp policy: 0=current student (self-play), 1=historical league, 2=DouZero_WP, 3=DouZero_ADP
        r = np.random.rand()
        if r < 0.45:
            return 0
        if r < 0.70:
            return 1
        if r < 0.85:
            return 2
        return 3

    def rotate_league_opponent():
        snap = league_pool[int(np.random.randint(len(league_pool)))]
        for r in ROLE_NAMES:
            opp_models[r].load_state_dict(snap[r])
            opp_models[r].eval()

    prev_active_camp = None
    while updates < args.max_updates:
        active_camp = current_active_camp(updates)
        if prev_active_camp is not None and active_camp != prev_active_camp:
            # Flush stale in-flight episodes from the previous camp phase so every
            # actor update in the new camp phase receives 100% matching on-policy data.
            ep_done[:] = True
            ep_meta = [None] * args.envs
            finished_episodes.clear()
            rotate_league_opponent()
            print(f"[rl-v5] camp-switch {prev_active_camp} -> {active_camp} at upd={updates}", flush=True)
        prev_active_camp = active_camp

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
                    # Policy per camp: active camp ALWAYS runs current student (0) with on-policy Boltzmann;
                    # opposing camp runs sampled opponent kind (0=frozen current student, 1=league, 2=WP, 3=ADP).
                    opp_k = pick_opp_kind()
                    if active_camp == "farmers":
                        camp_pol = {"ll": opp_k, "fm": 0}
                    elif active_camp == "landlord":
                        camp_pol = {"ll": 0, "fm": opp_k}
                    else:
                        # Critic warmup: balanced mixture across both camps
                        camp_pol = {"ll": 0 if np.random.rand() < 0.7 else opp_k, "fm": 0 if np.random.rand() < 0.7 else opp_k}
                    ep_meta[e] = {
                        "camp_pol": camp_pol,
                        "active_camp": active_camp,
                        "revealed": bool(rms[j] == 1),
                        "landlord_seat": -1,
                        "traj": [],
                        "steps": 0,
                    }

        active_ids = np.where(~ep_done)[0].astype(np.int32)
        if len(active_ids) == 0:
            continue

        obs = pool.get_obs_v3_batch(active_ids, need_dz=True, need_oracle=True)
        chosen = np.zeros(len(active_ids), dtype=np.int32)
        old_logp = np.zeros(len(active_ids), dtype=np.float32)

        # Partition active envs by (policy_kind, role, is_learning_actor)
        # kind: 0=student(boltzmann if learning else greedy), 1=league(greedy), 2=DZ_WP, 3=DZ_ADP
        st_learn_groups = {0: [], 1: [], 2: []}
        st_eval_groups = {0: [], 1: [], 2: []}
        opp_groups = {0: [], 1: [], 2: []}
        dz_wp_groups = {0: [], 1: [], 2: []}
        dz_adp_groups = {0: [], 1: [], 2: []}

        for li, e in enumerate(active_ids):
            meta = ep_meta[e]
            meta["landlord_seat"] = int(obs["landlords"][li])
            role = int(obs["roles"][li])
            camp = "ll" if role == 0 else "fm"
            pol = meta["camp_pol"][camp]
            is_learning = (pol == 0) and (
                (meta["active_camp"] == "landlord" and role == 0)
                or (meta["active_camp"] == "farmers" and role != 0)
            )
            if is_learning:
                st_learn_groups[role].append(li)
            elif pol == 0:
                st_eval_groups[role].append(li)
            elif pol == 1:
                opp_groups[role].append(li)
            elif pol == 2:
                dz_wp_groups[role].append(li)
            else:
                dz_adp_groups[role].append(li)

        def run_v3_group(models_dict, groups, sample_boltzmann: bool):
            for role in (0, 1, 2):
                lis = groups[role]
                if not lis:
                    continue
                model = models_dict[ROLE_NAMES[role]]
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
                    if sample_boltzmann:
                        logits = (local - float(np.max(local))) / POLICY_TAU
                        ex = np.exp(np.clip(logits, -40.0, 0.0))
                        probs = ex / np.sum(ex)
                        a = int(np.random.choice(ln, p=probs)) if ln > 1 else 0
                        chosen[li] = a
                        old_logp[li] = float(np.log(max(probs[a], 1e-8)))
                    else:
                        chosen[li] = int(np.argmax(local))

        def run_dz_group(teachers_dict, groups):
            for role in (0, 1, 2):
                lis = groups[role]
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
                    tv = teachers_dict[ROLE_NAMES[role]].forward_grouped(z_b, xin, rep).float().cpu().numpy()
                off = 0
                for li, ln in zip(lis, al):
                    chosen[li] = int(np.argmax(tv[off : off + ln]))
                    off += ln

        with torch.no_grad():
            run_v3_group(students, st_learn_groups, sample_boltzmann=True)
            run_v3_group(students, st_eval_groups, sample_boltzmann=False)
            run_v3_group(opp_models, opp_groups, sample_boltzmann=False)
            run_dz_group(teachers_wp, dz_wp_groups)
            run_dz_group(teachers_adp, dz_adp_groups)

        # Record trajectory transitions before stepping
        for li, e in enumerate(active_ids):
            meta = ep_meta[e]
            seat = int(obs["seats"][li])
            role = int(obs["roles"][li])
            ln = int(obs["act_counts"][li])
            o = int(obs["act_offsets"][li])
            camp = "ll" if role == 0 else "fm"
            was_learning = (meta["camp_pol"][camp] == 0) and (
                (meta["active_camp"] == "landlord" and role == 0)
                or (meta["active_camp"] == "farmers" and role != 0)
            )
            rec = {
                "seat": seat,
                "role": role,
                "was_learning": was_learning,
                "oracle": obs["oracle"][li].copy(),
                "ctx": obs["ctx"][li].copy(),
                "z_last": obs["z"][li, -1].copy(),
                "plays_gap": float(obs["plays_gap"][li]),
            }
            if was_learning:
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

        done, ll_won, _, _, _, seat_deltas = pool.step_batch(active_ids, chosen, auto_double=True)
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

        # ----- 1. Train PerfectDou PTIE Omniscient Critic with DreamerV3 Symlog Loss -----
        all_ora, all_ctx, all_zl, all_ywin, all_r = [], [], [], [], []
        ep_slices = []
        cursor = 0
        for meta in batch_eps:
            traj = meta["traj"]
            ll_seat = meta["landlord_seat"]
            if not traj or ll_seat < 0:
                continue
            ll_w = meta["landlord_won"]
            sdeltas = meta["seat_deltas"]
            # FPDou exact 2-player zero-sum team score normalized to unit-stake (up to 16x bombs/springs)
            r_ll_team = float(np.clip(sdeltas[ll_seat] / 20.0, -16.0, 16.0))
            start_c = cursor
            for rec in traj:
                is_ll = rec["role"] == 0
                won = ll_w if is_ll else (not ll_w)
                r_team = r_ll_team if is_ll else (-r_ll_team)
                all_ora.append(rec["oracle"])
                all_ctx.append(rec["ctx"])
                all_zl.append(rec["z_last"])
                all_ywin.append(1.0 if won else 0.0)
                all_r.append(r_team)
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
                l_cv = l_cv + (float(w_m.sum().item()) / n_b) * _symlog_smooth_l1(cv_f[w_m, 1], rb[w_m], beta=0.25)
            if l_m.any():
                l_cv = l_cv + (float(l_m.sum().item()) / n_b) * _symlog_smooth_l1(cv_f[l_m, 2], rb[l_m], beta=0.25)
            pc_b = torch.sigmoid(cv_f[:, 0])
            ev_b = pc_b * cv_f[:, 1] + (1.0 - pc_b) * cv_f[:, 2]
            l_cev = _symlog_smooth_l1(ev_b, rb, beta=0.25)
            closs = l_cw + 0.70 * l_cv + 0.30 * l_cev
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
                    f"[rl-v5] critic-warmup upd={updates}/{args.critic_warmup} deals={deals_started} "
                    f"c_loss={c_loss_sum/max(1,c_steps):.3f} elapsed={time.time()-t_start:.0f}s",
                    flush=True,
                )
            continue

        # ----- 3. Compute Score-Aware Omniscient Values & Multi-Step GAE Advantages -----
        critic.eval()
        with torch.no_grad(), torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
            cv_all = critic(ora_t, ctx_t, zl_t).float().cpu().numpy()
        pc_all = 1.0 / (1.0 + np.exp(-np.clip(cv_all[:, 0], -20.0, 20.0)))
        vc_win = cv_all[:, 1]
        vc_loss = cv_all[:, 2]

        beta_ptie = args.ptie_beta
        gae_lam = args.gae_lam

        role_samples = {0: [], 1: [], 2: []}
        for meta, s_c, e_c in ep_slices:
            traj = meta["traj"]
            n_t = len(traj)
            if n_t == 0:
                continue

            # Precompute omniscient score-aware utility at each step
            u_cur = np.empty(n_t, dtype=np.float32)
            for ti in range(n_t):
                gi = s_c + ti
                u_cur[ti] = _critic_utility_np(float(pc_all[gi]), float(vc_win[gi]), float(vc_loss[gi]))

            # Backward zero-sum Multi-Step GAE across alternating camp turns
            gae_arr = np.zeros(n_t, dtype=np.float32)
            next_gae = 0.0
            for ti in range(n_t - 1, -1, -1):
                gi = s_c + ti
                rec = traj[ti]
                y_w = all_ywin[gi]
                r_n = all_r[gi]
                if ti + 1 < n_t:
                    nxt = traj[ti + 1]
                    same_camp = (nxt["role"] == 0) == (rec["role"] == 0)
                    sign = 1.0 if same_camp else -1.0
                    u_nxt = sign * float(u_cur[ti + 1])
                    nxt_gap = nxt["plays_gap"] if same_camp else (-nxt["plays_gap"])
                    d_gap = float(np.clip(nxt_gap - rec["plays_gap"], -2.0, 2.0))
                    delta = 0.035 * d_gap + u_nxt - float(u_cur[ti])
                    gae = delta + gae_lam * sign * next_gae
                else:
                    u_term = (2.0 * y_w - 1.0) + 0.32 * _symlog_np(r_n)
                    gae = u_term - float(u_cur[ti])
                gae_arr[ti] = gae
                next_gae = gae

            for ti, rec in enumerate(traj):
                if not rec["was_learning"]:
                    continue
                gi = s_c + ti
                y_w = all_ywin[gi]
                r_n = all_r[gi]
                if ti + 1 < n_t:
                    gn = s_c + ti + 1
                    nxt = traj[ti + 1]
                    same_camp = (nxt["role"] == 0) == (rec["role"] == 0)
                    p_nxt = float(pc_all[gn]) if same_camp else (1.0 - float(pc_all[gn]))
                    rw_nxt = float(vc_win[gn]) if same_camp else (-float(vc_loss[gn]))
                    rl_nxt = float(vc_loss[gn]) if same_camp else (-float(vc_win[gn]))
                else:
                    p_nxt = y_w
                    rw_nxt = r_n
                    rl_nxt = r_n

                tgt_pw = (1.0 - beta_ptie) * y_w + beta_ptie * p_nxt
                tgt_rw = (1.0 - beta_ptie) * r_n + beta_ptie * float(np.clip(rw_nxt, 0.5, 16.0))
                tgt_rl = (1.0 - beta_ptie) * r_n + beta_ptie * float(np.clip(rl_nxt, -16.0, -0.5))
                role_samples[rec["role"]].append((rec, y_w, tgt_pw, tgt_rw, tgt_rl, r_n, float(gae_arr[ti])))

        # ----- 4. Update active camp roles with AlphaDou Symlog + PTIE-PPO + Belief + KL -----
        progress = max(0.0, (updates - args.critic_warmup) / max(1, args.max_updates - args.critic_warmup))
        kl_w = args.kl_coef * (1.0 - 0.70 * progress)
        stat_str = []
        update_roles = (1, 2) if active_camp == "farmers" else (0,)

        for role in update_roles:
            items = role_samples[role]
            if len(items) < 24:
                continue
            rname = ROLE_NAMES[role]
            model = students[rname]
            ref_m = ref_students[rname]
            opt = actor_opts[rname]
            sched = actor_scheds[rname]
            model.train()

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

                # A. AlphaDou + DreamerV3 Symlog Value Calibration (scale-invariant 1x..16x)
                l_win = F.binary_cross_entropy_with_logits(qc[:, 0], tgt_pw)
                w_m = y_win_hard > 0.5
                l_m = ~w_m
                l_qfac = torch.zeros((), device=device)
                if w_m.any():
                    l_qfac = l_qfac + (float(w_m.sum().item()) / bsz) * _symlog_smooth_l1(qc[w_m, 1], tgt_rw[w_m], beta=0.25)
                if l_m.any():
                    l_qfac = l_qfac + (float(l_m.sum().item()) / bsz) * _symlog_smooth_l1(qc[l_m, 2], tgt_rl[l_m], beta=0.25)
                pw_c = torch.sigmoid(qc[:, 0])
                ev_c = pw_c * qc[:, 1] + (1.0 - pw_c) * qc[:, 2]
                l_ev = _symlog_smooth_l1(ev_c, r_raw, beta=0.25)
                loss_alphadou = 0.45 * l_win + 0.35 * l_qfac + 0.25 * l_ev

                # B. Score-Aware PerfectDou PTIE-GAE Clipped PPO Policy Loss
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

                pi_2d = log_pi_2d.exp()
                ent = -torch.where(valid_2d, pi_2d * log_pi_2d, torch.zeros_like(pi_2d)).sum(dim=-1)
                ent_mean = (ent * multi_m).sum() / multi_m.sum().clamp_min(1.0)

                # C. DouZero+ Auxiliary Opponent Belief Loss
                unk = 1.0 - bmask
                loss_bel = (F.binary_cross_entropy_with_logits(blog_f, btgt, reduction="none") * unk).sum() / unk.sum().clamp_min(1.0)

                # D. Decaying KL anchor to Stage 1 ref on unrevealed states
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
        if updates % 20 == 0:
            rotate_league_opponent()

        if updates == args.critic_warmup + 1 or updates % args.log_every == 0:
            print(
                f"[rl-v5] upd={updates}/{args.max_updates} camp={active_camp:8s} deals={deals_started} "
                f"c_loss={c_loss_sum/max(1,c_steps):.3f} kl_w={kl_w:.3f} "
                f"{' '.join(stat_str)} elapsed={time.time()-t_start:.0f}s",
                flush=True,
            )

        if updates > args.critic_warmup and ((updates - args.critic_warmup) % args.eval_every == 0 or updates == args.max_updates):
            ev_wp = eval_v3_vs_douzero(students, teachers_wp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
            ev_adp = eval_v3_vs_douzero(students, teachers_adp, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
            ev_rev = eval_v3_vs_douzero(students, teachers_wp, device, deals=max(80, args.eval_deals // 2), seed=20261215, reveal_mode=1)
            ev_init = eval_v3_vs_v3(students, ref_students, device, deals=args.eval_deals, seed=20261215, reveal_mode=0)
            ll_sc, fm_sc = camp_scores(ev_wp, ev_adp, ev_rev, ev_init)
            print(
                f"[rl-v5-eval] upd={updates} vs WP: {ev_wp['w_student']}/{ev_wp['deals']} ({ev_wp['diff_pp']:+.1f}pp "
                f"LL {ev_wp['ll_s']}:{ev_wp['ll_t']} FM {ev_wp['fm_s']}:{ev_wp['fm_t']} d={ev_wp['delta_diff']:+.1f}) | "
                f"vs ADP: {ev_adp['w_student']}/{ev_adp['deals']} ({ev_adp['diff_pp']:+.1f}pp "
                f"LL {ev_adp['ll_s']}:{ev_adp['ll_t']} FM {ev_adp['fm_s']}:{ev_adp['fm_t']} d={ev_adp['delta_diff']:+.1f}) | "
                f"rev={ev_rev['diff_pp']:+.1f}pp vs S1={ev_init['diff_pp']:+.1f}pp(d={ev_init['delta_diff']:+.1f}) | "
                f"ll_sc={ll_sc:+.1f} fm_sc={fm_sc:+.1f} bel={ev_wp['belief_acc']:.1f}%",
                flush=True,
            )

            # Add strong snapshot to historical Fictitious Play league (keep max 8)
            if ev_wp["diff_pp"] >= base_wp["diff_pp"] - 2.0 or ev_adp["diff_pp"] >= base_adp["diff_pp"] - 2.0:
                league_pool.append(_clone_cpu_sd(students))
                if len(league_pool) > 8:
                    league_pool.pop(1)  # always retain index 0 (Stage 1 anchor)

            latest_payload = {r: students[r].state_dict() for r in ROLE_NAMES}
            latest_payload["meta"] = {
                "updates": updates,
                "eval_wp": ev_wp,
                "eval_adp": ev_adp,
                "eval_rev": ev_rev,
                "eval_init": ev_init,
                "arch": "DDZNetV3",
            }
            out_latest = args.out_name.replace(".pt", "_latest.pt") if args.out_name.endswith(".pt") else (args.out_name + "_latest.pt")
            torch.save(latest_payload, ckpt_dir / out_latest)

            improved = False
            if ll_sc > best_ll_score:
                best_ll_score = ll_sc
                best_ll_sd = _clone_role_cpu(students["landlord"])
                improved = True
                print(f"[rl-v5-eval] NEW BEST LANDLORD (ll_sc={ll_sc:+.2f})", flush=True)
            if fm_sc > best_fm_score:
                best_fm_score = fm_sc
                best_fm_sd = {
                    "landlord_down": _clone_role_cpu(students["landlord_down"]),
                    "landlord_up": _clone_role_cpu(students["landlord_up"]),
                }
                improved = True
                print(f"[rl-v5-eval] NEW BEST FARMERS (fm_sc={fm_sc:+.2f})", flush=True)
            if improved:
                save_assembled_best({
                    "updates": updates,
                    "best_ll_score": best_ll_score,
                    "best_fm_score": best_fm_score,
                    "eval_wp": ev_wp,
                    "eval_adp": ev_adp,
                    "eval_rev": ev_rev,
                    "eval_init": ev_init,
                    "arch": "DDZNetV3",
                })
                print(f"[rl-v5-eval] SAVED assembled best -> {best_path}", flush=True)

        now = time.time()
        if now - last_log > 60:
            last_log = now
            print(f"[rl-v5] heartbeat upd={updates}/{args.max_updates} camp={active_camp} deals={deals_started} elapsed={now-t_start:.0f}s", flush=True)

    pool.close()
    if not best_path.is_file():
        save_assembled_best({"updates": 0, "note": "fallback to stage1 best", "arch": "DDZNetV3"})
    print(f"[rl-v5] DONE best_ll={best_ll_score:+.2f} best_fm={best_fm_score:+.2f} saved={best_path} elapsed={time.time()-t_start:.0f}s", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", type=str, default=None)
    ap.add_argument("--teachers-dir", type=str, default=None)
    ap.add_argument("--ckpt-dir", type=str, default=None)
    ap.add_argument("--init-ckpt", type=str, default=None)
    ap.add_argument("--out-name", type=str, default="ddz_v3_rl.pt")
    ap.add_argument("--envs", type=int, default=192)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--episodes-per-update", type=int, default=64)
    ap.add_argument("--batch-states", type=int, default=768)
    ap.add_argument("--micro-batch", type=int, default=128)
    ap.add_argument("--max-updates", type=int, default=1200)
    ap.add_argument("--alt-period", type=int, default=40)
    ap.add_argument("--gae-lam", type=float, default=0.88)
    ap.add_argument("--lr", type=float, default=4.5e-5)
    ap.add_argument("--kl-coef", type=float, default=0.10)
    ap.add_argument("--ppo-coef", type=float, default=1.0)
    ap.add_argument("--ppo-clip", type=float, default=0.15)
    ap.add_argument("--ent-coef", type=float, default=0.003)
    ap.add_argument("--ptie-beta", type=float, default=0.35)
    ap.add_argument("--critic-warmup", type=int, default=45)
    ap.add_argument("--reveal-frac", type=float, default=0.22)
    ap.add_argument("--log-every", type=int, default=25)
    ap.add_argument("--eval-every", type=int, default=80)
    ap.add_argument("--eval-deals", type=int, default=200)
    ap.add_argument("--seed", type=int, default=5055)
    train_rl_v3(ap.parse_args())
