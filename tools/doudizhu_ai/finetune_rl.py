"""RL fine-tuning of the distilled DDZCardNet in the exact C++ rules engine.

Includes OmniscientCritic variance-reduced next-state targets, batched GPU
inference across active environments, periodic dev-100 evaluation on both
unrevealed and reveal modes, and best-checkpoint selection.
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
from model import DDZCardNet, OmniscientCritic, load_douzero_teacher
from paths import default_checkpoints_dir, default_teachers_dir
from sim_env import SimPool, state_x

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]


def quick_eval_vs_advanced(student_models, n_envs=32, deals=100, seed=20261215, reveal_mode=0):
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    pool = SimPool(n_envs)
    tasks = [(d, d % 3, dep) for d in range(deals) for dep in range(2)]
    outcomes = {}
    for start in range(0, len(tasks), n_envs):
        chunk = tasks[start : start + n_envs]
        for i, (d, rot, dep) in enumerate(chunk):
            seed0 = 0x0F1E2D3C4B5A6978 ^ ((d + 1) * 0xD6E8FEB86659FD93)
            seed1 = 0x8877665544332211 ^ ((d + 1) * 0x9E3779B97F4A7C15)
            rc = pool.reset(i, seed0, seed1, reveal_mode)
            if rc != 0:
                raise RuntimeError(f"reset failed rc={rc}")
        active = [True] * len(chunk)
        steps = [0] * len(chunk)
        out = [None] * len(chunk)
        while any(active):
            student_indices = {0: [], 1: [], 2: []}
            env_actions = [None] * len(chunk)
            active_indices = [i for i in range(len(chunk)) if active[i]]
            obs_cache = {}
            for i in active_indices:
                d, rot, dep = chunk[i]
                obs = pool.get_obs(i)
                obs_cache[i] = obs
                seat = obs["seat"]
                if dep == 0 and seat == rot:
                    student_indices[obs["role"]].append(i)
                else:
                    env_actions[i] = pool.bot_action(i, 1, 1000 + d * 31 + steps[i] * 17 + len(chunk))
            for role in (0, 1, 2):
                idxs = student_indices[role]
                if not idxs:
                    continue
                z_b = torch.stack([torch.from_numpy(obs_cache[i]["z"]) for i in idxs], dim=0).to(device)
                x_b = torch.stack([torch.from_numpy(state_x(obs_cache[i], "ext")) for i in idxs], dim=0).to(device)
                s_proj = student_models[ROLE_NAMES[role]].encode_state(z_b, x_b)
                act_lens = [obs_cache[i]["actions_ext"].shape[0] for i in idxs]
                a_flat = torch.cat(
                    [torch.from_numpy(obs_cache[i]["actions_ext"]) for i in idxs], dim=0
                ).to(device)
                s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                with torch.no_grad():
                    q = student_models[ROLE_NAMES[role]].score_actions(s_rep, a_flat)
                    score = q[:, 0] + 0.08 * torch.tanh(q[:, 1] * 0.25)
                off = 0
                for i, ln in zip(idxs, act_lens):
                    env_actions[i] = int(torch.argmax(score[off : off + ln]).item())
                    off += ln
            for i in active_indices:
                obs = obs_cache[i]
                done, landlord_won, _, _ = pool.step(i, env_actions[i])
                steps[i] += 1
                if done:
                    active[i] = False
                    out[i] = (obs["landlord_seat"], landlord_won)
        for i, (d, rot, dep) in enumerate(chunk):
            outcomes[(d, dep)] = out[i]
    pool.close()
    w_e = w_a = ll_e = ll_a = fm_e = fm_a = 0
    for d in range(deals):
        rot = d % 3
        ll_seat, won_e = outcomes[(d, 0)]
        _, won_a = outcomes[(d, 1)]
        if rot == ll_seat:
            ce, ca = won_e, won_a
            ll_e += int(ce); ll_a += int(ca)
        else:
            ce, ca = (not won_e), (not won_a)
            fm_e += int(ce); fm_a += int(ca)
        w_e += int(ce); w_a += int(ca)
    return w_e, deals, w_a, ll_e, ll_a, fm_e, fm_a


def train_rl(args):
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    teachers_dir = pathlib.Path(args.teachers_dir) if args.teachers_dir else default_teachers_dir(args.workdir)
    ckpt_dir = pathlib.Path(args.ckpt_dir) if args.ckpt_dir else default_checkpoints_dir(args.workdir)
    init_ckpt = pathlib.Path(args.init_ckpt) if args.init_ckpt else (ckpt_dir / "student_distill.pt")
    print(f"[rl] device={device} init_ckpt={init_ckpt} teachers={teachers_dir} ckpt_dir={ckpt_dir}")

    students = {r: DDZCardNet(r).to(device) for r in ROLE_NAMES}
    ref_students = {r: DDZCardNet(r).to(device) for r in ROLE_NAMES}
    base_sd = torch.load(str(init_ckpt), map_location=device, weights_only=False)
    for r in ROLE_NAMES:
        students[r].load_state_dict(base_sd[r])
        ref_students[r].load_state_dict(base_sd[r])
        for p in ref_students[r].parameters():
            p.requires_grad_(False)
        ref_students[r].eval()

    teachers_wp = {r: load_douzero_teacher(str(teachers_dir / "douzero_WP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    for p in [p for t in teachers_wp.values() for p in t.parameters()]:
        p.requires_grad_(False)

    critic = OmniscientCritic().to(device)
    critic_opt = torch.optim.AdamW(critic.parameters(), lr=1e-3, weight_decay=1e-4)

    params = [p for r in ROLE_NAMES for p in students[r].parameters()]
    opt = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-4)

    pool = SimPool(args.envs)
    env_meta = [None] * args.envs
    episode_done = [True] * args.envs
    deals_done = 0
    updates = 0
    t_start = time.time()

    def choose_policy_mix():
        r = np.random.rand()
        if r < 0.55:
            return [0, 0, 0]
        elif r < 0.80:
            if np.random.rand() < 0.5:
                return [0, 0, 1]
            return [0, 1, 1]
        else:
            if np.random.rand() < 0.5:
                return [0, 0, 2]
            return [0, 2, 2]

    def critic_input(obs):
        z_last = obs["z"][-1]
        return np.concatenate([z_last, obs["x_dz"], obs["oracle"]])

    def map_douzero_to_ours(obs, t_idx):
        target = obs["actions_dz"][t_idx]
        ours = obs["actions_ext"]
        diff = np.max(np.abs(ours[:, :54] - target[None, :]), axis=1)
        return int(np.argmin(diff))

    base_eval_w, _, base_eval_a, base_ll_e, base_ll_a, base_fm_e, base_fm_a = quick_eval_vs_advanced(
        ref_students, n_envs=32, deals=100, seed=20261215, reveal_mode=0
    )
    base_rv_e, _, base_rv_a, base_rv_ll_e, base_rv_ll_a, base_rv_fm_e, base_rv_fm_a = quick_eval_vs_advanced(
        ref_students, n_envs=32, deals=100, seed=20261215, reveal_mode=1
    )
    base_gain = (base_eval_w - base_eval_a) / 100.0
    base_ll_gain = base_ll_e - base_ll_a
    base_fm_gain = base_fm_e - base_fm_a
    base_rv_gain = (base_rv_e - base_rv_a) / 100.0
    print(f"[rl] baseline dev-100: E {base_eval_w} A {base_eval_a} LL {base_ll_e}:{base_ll_a} FM {base_fm_e}:{base_fm_a} | reveal {base_rv_e}:{base_rv_a}", flush=True)

    best_score = base_gain + 0.5 * base_rv_gain
    finished_episodes = []
    last_log = time.time()

    while updates < args.max_updates:
        for e in range(args.envs):
            if not episode_done[e]:
                continue
            reveal_mode = 1 if np.random.rand() < args.reveal_frac else 0
            seed0 = 0x11112222 + args.seed * 1000003 + deals_done * 7919
            seed1 = 0x33334444 + args.seed * 2000003 + deals_done * 104729
            rc = pool.reset(e, seed0, seed1, reveal_mode)
            if rc != 0:
                episode_done[e] = True
                continue
            deals_done += 1
            env_meta[e] = {"policies": choose_policy_mix(), "traj": [], "steps": 0}
            episode_done[e] = False

        active_indices = [e for e in range(args.envs) if not episode_done[e] and env_meta[e] is not None]
        obs_cache = {}
        student_envs = {0: [], 1: [], 2: []}
        teacher_envs = {0: [], 1: [], 2: []}
        for e in active_indices:
            meta = env_meta[e]
            if meta["steps"] > 160:
                env_meta[e] = None
                episode_done[e] = True
                continue
            obs = pool.get_obs(e)
            obs_cache[e] = obs
            seat = obs["seat"]
            pol = meta["policies"][seat]
            if pol == 0:
                student_envs[obs["role"]].append(e)
            elif pol == 1:
                teacher_envs[obs["role"]].append(e)

        env_action = {}
        # Batched student policy actions
        for role in (0, 1, 2):
            idxs = student_envs[role]
            if not idxs:
                continue
            z_b = torch.stack([torch.from_numpy(obs_cache[e]["z"]) for e in idxs], dim=0).to(device)
            xs_b = torch.stack([torch.from_numpy(state_x(obs_cache[e], "ext")) for e in idxs], dim=0).to(device)
            act_lens = [obs_cache[e]["actions_ext"].shape[0] for e in idxs]
            a_flat = torch.cat([torch.from_numpy(obs_cache[e]["actions_ext"]) for e in idxs], dim=0).to(device)
            with torch.no_grad():
                s_proj = students[ROLE_NAMES[role]].encode_state(z_b, xs_b)
                s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                q = students[ROLE_NAMES[role]].score_actions(s_rep, a_flat)
                score = q[:, 0] + 0.08 * torch.tanh(q[:, 1] * 0.25)
            off = 0
            for e, ln in zip(idxs, act_lens):
                if np.random.rand() < args.epsilon:
                    env_action[e] = int(np.random.randint(ln))
                else:
                    env_action[e] = int(torch.argmax(score[off : off + ln]).item())
                off += ln
        # Batched teacher policy actions
        for role in (0, 1, 2):
            idxs = teacher_envs[role]
            if not idxs:
                continue
            z_list, x_list, a_list, slices, act_lens = [], [], [], [], []
            offset = 0
            for e in idxs:
                obs = obs_cache[e]
                na = obs["actions_dz"].shape[0]
                z_list.append(torch.from_numpy(obs["z"]).to(device))
                xb = obs["x_dz"][: 319 if role == 0 else 430]
                x_list.append(torch.from_numpy(xb).to(device).expand(na, -1))
                a_list.append(torch.from_numpy(obs["actions_dz"]).to(device))
                slices.append((offset, offset + na))
                act_lens.append(na)
                offset += na
            z_b = torch.stack(z_list, dim=0)
            x_in = torch.cat([torch.cat(x_list, dim=0), torch.cat(a_list, dim=0)], dim=-1)
            with torch.no_grad():
                tvals = teachers_wp[ROLE_NAMES[role]].forward_grouped(z_b, x_in, act_lens).cpu()
            for e, (s, en) in zip(idxs, slices):
                t_idx = int(torch.argmax(tvals[s:en]).item())
                env_action[e] = map_douzero_to_ours(obs_cache[e], t_idx)
        # Bot policy actions
        for e in active_indices:
            if e not in obs_cache:
                continue
            meta = env_meta[e]
            obs = obs_cache[e]
            seat = obs["seat"]
            pol = meta["policies"][seat]
            if pol == 2:
                env_action[e] = pool.bot_action(e, 1, 5000 + e * 31 + meta["steps"] * 17)

        for e in active_indices:
            if e not in obs_cache:
                continue
            obs = obs_cache[e]
            meta = env_meta[e]
            seat = obs["seat"]
            role = obs["role"]
            action = env_action[e]
            pol = meta["policies"][seat]
            meta["traj"].append({
                "role": role,
                "seat": seat,
                "z": obs["z"].copy(),
                "x_state": state_x(obs, "ext").copy(),
                "x_actions": obs["actions_ext"].copy(),
                "chosen": action,
                "revealed": bool(obs["x_ext"][54] > 0.5) if role != 0 else False,
                "critic_x": critic_input(obs),
                "policies": list(meta["policies"]),
                "was_student": pol == 0,
            })
            meta["steps"] += 1
            done, landlord_won, landlord_delta, bombs = pool.step(e, action)
            if done:
                meta["landlord_won"] = landlord_won
                meta["landlord_delta"] = landlord_delta
                finished_episodes.append(meta)
                env_meta[e] = None
                episode_done[e] = True

        now = time.time()
        if now - last_log > 30:
            last_log = now
            print(f"[rl] alive updates={updates}/{args.max_updates} deals={deals_done} buf={len(finished_episodes)} elapsed={now - t_start:.0f}s", flush=True)

        if len(finished_episodes) < args.min_finished:
            continue

        batch_metas = finished_episodes
        finished_episodes = []

        batch_critic = []
        batch_students = {0: [], 1: [], 2: []}
        all_critic_recs = []
        for meta in batch_metas:
            traj = meta["traj"]
            if not traj:
                continue
            g_wp_ll = 1.0 if meta["landlord_won"] else -1.0
            g_adp_ll = float(np.clip(meta["landlord_delta"] / 10.0, -4.0, 4.0))
            for t_idx, rec in enumerate(traj):
                role = rec["role"]
                g_wp = g_wp_ll if role == 0 else -g_wp_ll
                g_adp = g_adp_ll if role == 0 else -g_adp_ll
                if rec["was_student"]:
                    batch_critic.append((rec["critic_x"], g_wp, g_adp))
                all_critic_recs.append((rec, g_wp, g_adp, t_idx, traj))

        # Train critic
        if len(batch_critic) >= 32:
            n_c = min(len(batch_critic), args.batch_size * 4)
            idxs = np.random.choice(len(batch_critic), size=n_c, replace=False)
            cx = torch.from_numpy(np.stack([batch_critic[i][0] for i in idxs])).to(device)
            cwp = torch.tensor([batch_critic[i][1] for i in idxs], dtype=torch.float32, device=device)
            cadp = torch.tensor([batch_critic[i][2] for i in idxs], dtype=torch.float32, device=device)
            pred = critic(cx)
            closs = F.smooth_l1_loss(pred[:, 0], cwp) + 0.5 * F.smooth_l1_loss(pred[:, 1], cadp)
            critic_opt.zero_grad()
            closs.backward()
            torch.nn.utils.clip_grad_norm_(critic.parameters(), 1.0)
            critic_opt.step()

        # Compute variance-reduced targets using critic for non-terminal steps
        use_critic = updates >= 30
        if use_critic and all_critic_recs:
            next_cxs = []
            next_meta_idx = []
            for rec, g_wp, g_adp, t_idx, traj in all_critic_recs:
                if t_idx + 1 < len(traj):
                    nxt = traj[t_idx + 1]
                    next_cxs.append(nxt["critic_x"])
                    next_meta_idx.append((nxt["role"], rec["role"]))
                else:
                    next_cxs.append(None)
                    next_meta_idx.append(None)
            valid_pos = [i for i, x in enumerate(next_cxs) if x is not None]
            next_preds = {}
            if valid_pos:
                cx_all = torch.from_numpy(
                    np.stack([next_cxs[i] for i in valid_pos])
                ).to(device)
                with torch.no_grad():
                    v_all = critic(cx_all).cpu().numpy()
                for j, i in enumerate(valid_pos):
                    next_preds[i] = (float(v_all[j, 0]), float(v_all[j, 1]))

        for idx_rec, (rec, g_wp, g_adp, t_idx, traj) in enumerate(all_critic_recs):
            role = rec["role"]
            tgt_wp = g_wp
            tgt_adp = g_adp
            if use_critic and t_idx + 1 < len(traj) and idx_rec in next_preds:
                nxt_role, cur_role = next_meta_idx[idx_rec]
                same_camp = (nxt_role == 0) == (cur_role == 0)
                sign = 1.0 if same_camp else -1.0
                nv_wp, nv_adp = next_preds[idx_rec]
                nv_wp = max(-1.0, min(1.0, sign * nv_wp))
                nv_adp = max(-4.0, min(4.0, sign * nv_adp))
                tgt_wp = 0.75 * g_wp + 0.25 * nv_wp
                tgt_adp = 0.75 * g_adp + 0.25 * nv_adp
            batch_students[role].append((rec, tgt_wp, tgt_adp))

        # Student update per role
        for r in (0, 1, 2):
            items = batch_students[r]
            if len(items) < 8:
                continue
            opt.zero_grad()
            n = min(len(items), args.batch_size)
            idxs = np.random.choice(len(items), size=n, replace=False)
            for start in range(0, n, 32):
                sub = [items[i] for i in idxs[start : start + 32]]
                z_c = torch.stack([torch.from_numpy(x[0]["z"]) for x in sub]).to(device)
                xs_c = torch.stack([torch.from_numpy(x[0]["x_state"]) for x in sub]).to(device)
                act_lens = [x[0]["x_actions"].shape[0] for x in sub]
                a_flat = torch.cat([torch.from_numpy(x[0]["x_actions"]) for x in sub], dim=0).to(device)
                s_proj = students[ROLE_NAMES[r]].encode_state(z_c, xs_c)
                s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                q = students[ROLE_NAMES[r]].score_actions(s_rep, a_flat)
                chosen_idx = []
                off = 0
                for ln, rec in zip(act_lens, sub):
                    chosen_idx.append(off + rec[0]["chosen"])
                    off += ln
                chosen_idx_t = torch.tensor(chosen_idx, device=device)
                q_chosen = q[chosen_idx_t]
                gwp = torch.tensor([rec[1] for rec in sub], dtype=torch.float32, device=device)
                gadp = torch.tensor([rec[2] for rec in sub], dtype=torch.float32, device=device)
                l_rl = F.smooth_l1_loss(q_chosen[:, 0], gwp, beta=0.2) + 0.5 * F.smooth_l1_loss(q_chosen[:, 1], gadp, beta=1.0)

                # KL anchor to reference distilled model ONLY on unrevealed states
                unrevealed_mask = [not rec[0]["revealed"] for rec in sub]
                kl_anchor = torch.tensor(0.0, device=device)
                if any(unrevealed_mask):
                    with torch.no_grad():
                        ref_s_proj = ref_students[ROLE_NAMES[r]].encode_state(z_c, xs_c)
                        ref_s_rep = torch.repeat_interleave(ref_s_proj, torch.tensor(act_lens, device=device), dim=0)
                        ref_q = ref_students[ROLE_NAMES[r]].score_actions(ref_s_rep, a_flat)
                    n_kl = 0
                    off = 0
                    for idx_in, ln in enumerate(act_lens):
                        if unrevealed_mask[idx_in] and ln > 1:
                            kl_anchor = kl_anchor + F.kl_div(
                                F.log_softmax(q[off : off + ln, 0] / 0.15, dim=-1),
                                F.softmax(ref_q[off : off + ln, 0] / 0.15, dim=-1),
                                reduction="batchmean",
                            )
                            n_kl += 1
                        off += ln
                    if n_kl > 0:
                        kl_anchor = kl_anchor / n_kl
                loss = l_rl + args.kl_coef * kl_anchor
                loss.backward()
            torch.nn.utils.clip_grad_norm_(students[ROLE_NAMES[r]].parameters(), 1.0)
            opt.step()

        updates += 1
        if updates == 1 or updates % 20 == 0:
            print(f"[rl] updates={updates}/{args.max_updates} deals={deals_done} elapsed={time.time() - t_start:.0f}s", flush=True)

        if updates % args.eval_every == 0:
            for r in ROLE_NAMES:
                students[r].eval()
            w_e, n, w_a, ll_e, ll_a, fm_e, fm_a = quick_eval_vs_advanced(
                students, n_envs=32, deals=100, seed=20261215, reveal_mode=0
            )
            wr_e, nr, wr_a, llr_e, llr_a, fmr_e, fmr_a = quick_eval_vs_advanced(
                students, n_envs=32, deals=100, seed=20261215, reveal_mode=1
            )
            for r in ROLE_NAMES:
                students[r].train()
            gain = (w_e - w_a) / n
            ll_gain = ll_e - ll_a
            fm_gain = fm_e - fm_a
            rv_gain = (wr_e - wr_a) / nr
            print(f"[rl-eval] updates={updates} normal dev-{n}: {w_e}:{w_a} ({100 * gain:+.1f}pp) "
                  f"LL {ll_e}:{ll_a} FM {fm_e}:{fm_a} | reveal: {wr_e}:{wr_a} LL {llr_e}:{llr_a} FM {fmr_e}:{fmr_a}",
                  flush=True)
            ckpt_dir.mkdir(parents=True, exist_ok=True)
            torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, ckpt_dir / "student_rl_latest.pt")
            no_regress = (
                gain >= base_gain - 0.01
                and ll_gain >= base_ll_gain - 1
                and fm_gain >= base_fm_gain - 1
            )
            score = gain + 0.5 * rv_gain
            if no_regress and score > best_score:
                best_score = score
                torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, ckpt_dir / "student_rl.pt")
                print(f"[rl-eval] saved new best student_rl.pt (gain={gain:.3f} rv={rv_gain:.3f})", flush=True)

    ckpt_dir.mkdir(parents=True, exist_ok=True)
    out_path = ckpt_dir / "student_rl.pt"
    if not out_path.is_file():
        torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, out_path)
    print(f"[rl] saved {out_path}")
    pool.close()

    best_sd = torch.load(str(out_path), map_location=device, weights_only=False)
    for r in ROLE_NAMES:
        students[r].load_state_dict(best_sd[r])
        students[r].eval()
    w_e, n, w_a, ll_e, ll_a, fm_e, fm_a = quick_eval_vs_advanced(students, n_envs=32, deals=100, seed=20261215, reveal_mode=0)
    print(f"[rl-eval] final normal vs ADVANCED: {w_e}/{n} vs {w_a}/{n} LL {ll_e}:{ll_a} FM {fm_e}:{fm_a}", flush=True)
    we_r, n_r, wa_r, llr_e, llr_a, fmr_e, fmr_a = quick_eval_vs_advanced(students, n_envs=32, deals=100, seed=20261215, reveal_mode=1)
    print(f"[rl-eval] final reveal vs ADVANCED: {we_r}/{n_r} vs {wa_r}/{n_r} LL {llr_e}:{llr_a} FM {fmr_e}:{fmr_a}", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", type=str, default=None, help="Training workdir (or DDZ_AI_WORKDIR env)")
    ap.add_argument("--teachers-dir", type=str, default=None, help="Directory holding douzero_WP/")
    ap.add_argument("--ckpt-dir", type=str, default=None, help="Directory for checkpoints")
    ap.add_argument("--init-ckpt", type=str, default=None, help="Initial distilled checkpoint")
    ap.add_argument("--envs", type=int, default=64)
    ap.add_argument("--min-finished", type=int, default=16)
    ap.add_argument("--batch-size", type=int, default=64)
    ap.add_argument("--max-updates", type=int, default=400)
    ap.add_argument("--lr", type=float, default=1.5e-4)
    ap.add_argument("--kl-coef", type=float, default=0.6)
    ap.add_argument("--reveal-frac", type=float, default=0.35)
    ap.add_argument("--epsilon", type=float, default=0.05)
    ap.add_argument("--eval-every", type=int, default=100)
    ap.add_argument("--seed", type=int, default=888)
    args = ap.parse_args()
    train_rl(args)
