"""Online dual-teacher (douzero_WP + douzero_ADP) distillation into DDZCardNet.

Includes batched GPU evaluation, DAgger student-rollout data collection after
warm-up, and tuned dual-head loss (WP as primary signal, ADP as auxiliary).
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
from model import DDZCardNet, load_douzero_teacher
from paths import default_checkpoints_dir, default_teachers_dir
from sim_env import SimPool, state_x

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]


def quick_eval_vs_advanced(student_models, n_envs=32, deals=100, seed=20261215, batch_envs=32):
    """Vectorized dev win-rate check against C++ ADVANCED with batched GPU inference."""
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    pool = SimPool(batch_envs)
    tasks = [(d, d % 3, dep) for d in range(deals) for dep in range(2)]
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
                # Group actions to score per state via concat
                act_lens = [obs_cache[i]["actions_ext"].shape[0] for i in idxs]
                a_flat = torch.cat(
                    [torch.from_numpy(obs_cache[i]["actions_ext"]) for i in idxs], dim=0
                ).to(device)
                s_rep = torch.repeat_interleave(
                    s_proj, torch.tensor(act_lens, device=device), dim=0
                )
                with torch.no_grad():
                    q = student_models[ROLE_NAMES[role]].score_actions(s_rep, a_flat)
                    score = q[:, 0] + 0.08 * torch.tanh(q[:, 1] * 0.25)
                off = 0
                for i, ln in zip(idxs, act_lens):
                    local = score[off : off + ln]
                    env_actions[i] = int(torch.argmax(local).item())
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


def build_teacher_batch(envs_obs, teacher_wp_dict, teacher_adp_dict, device):
    """Batch teacher evaluation across a list of (role, obs) states grouped by role."""
    by_role = {0: [], 1: [], 2: []}
    for idx, (role, obs) in enumerate(envs_obs):
        by_role[role].append((idx, obs))
    q_wp = [None] * len(envs_obs)
    q_adp = [None] * len(envs_obs)
    for role in (0, 1, 2):
        items = by_role[role]
        if not items:
            continue
        z_list, x_list, a_list, slices, act_lens = [], [], [], [], []
        offset = 0
        for _, obs in items:
            na = obs["actions_dz"].shape[0]
            z_list.append(torch.from_numpy(obs["z"]).to(device))
            xb = obs["x_dz"][: 319 if role == 0 else 430]
            x_list.append(torch.from_numpy(xb).to(device).expand(na, -1))
            a_list.append(torch.from_numpy(obs["actions_dz"]).to(device))
            slices.append((offset, offset + na))
            act_lens.append(na)
            offset += na
        z_b = torch.stack(z_list, dim=0)       # (B, 5, 162)
        x_b = torch.cat(x_list, dim=0)         # (sum N, d)
        a_b = torch.cat(a_list, dim=0)         # (sum N, 54)
        x_in = torch.cat([x_b, a_b], dim=-1)   # (sum N, d+54)
        with torch.no_grad():
            v_wp = teacher_wp_dict[ROLE_NAMES[role]].forward_grouped(z_b, x_in, act_lens).cpu()
            v_adp = teacher_adp_dict[ROLE_NAMES[role]].forward_grouped(z_b, x_in, act_lens).cpu()
        for (orig_idx, _), (s, e) in zip(items, slices):
            q_wp[orig_idx] = v_wp[s:e]
            q_adp[orig_idx] = v_adp[s:e]
    return q_wp, q_adp


def train_distill(args):
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    teachers_dir = pathlib.Path(args.teachers_dir) if args.teachers_dir else default_teachers_dir(args.workdir)
    ckpt_dir = pathlib.Path(args.ckpt_dir) if args.ckpt_dir else default_checkpoints_dir(args.workdir)
    print(f"[distill] device={device} teachers={teachers_dir} ckpt_dir={ckpt_dir}")

    teachers_wp = {r: load_douzero_teacher(str(teachers_dir / "douzero_WP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    teachers_adp = {r: load_douzero_teacher(str(teachers_dir / "douzero_ADP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    for t in list(teachers_wp.values()) + list(teachers_adp.values()):
        for p in t.parameters():
            p.requires_grad_(False)

    students = {r: DDZCardNet(r).to(device) for r in ROLE_NAMES}
    if args.resume and pathlib.Path(args.resume).is_file():
        sd = torch.load(args.resume, map_location=device, weights_only=False)
        for r in ROLE_NAMES:
            students[r].load_state_dict(sd[r])
        print(f"[distill] resumed from {args.resume}")
    params = [p for r in ROLE_NAMES for p in students[r].parameters()]
    optimizer = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=max(1, args.max_steps), eta_min=args.lr * 0.1)

    pool = SimPool(args.envs)
    episode_done = [True] * args.envs
    episode_steps = [0] * args.envs
    episode_mode = [0] * args.envs  # 0=teacher selfplay, 1=teacher vs basic, 2=teacher vs advanced, 3=student selfplay (DAgger)
    deals_started = 0
    samples_seen = 0
    step_count = 0
    t_start = time.time()
    last_log = t_start
    best_wp_gain = -999.0
    best_agree = -1.0
    eval_history = []
    dagger_start_step = max(1, args.max_steps // 3)

    buffers = {0: [], 1: [], 2: []}
    batch_limit = args.batch_states

    def flush_roles(next_step_target):
        nonlocal step_count
        for r in (0, 1, 2):
            if step_count >= next_step_target:
                return
            if len(buffers[r]) < batch_limit:
                continue
            subset = buffers[r]
            buffers[r] = []
            optimizer.zero_grad()
            total_loss = 0.0
            n_chunks = 0
            num_chunks = (len(subset) + 63) // 64
            for start in range(0, len(subset), 64):
                chunk = subset[start : start + 64]
                z_c = torch.stack([x[0] for x in chunk]).to(device)
                xs_c = torch.stack([x[1] for x in chunk]).to(device)
                act_lens = [x[2].size(0) for x in chunk]
                a_flat = torch.cat([x[2] for x in chunk], dim=0).to(device)
                t_wp = torch.cat([x[3] for x in chunk], dim=0).to(device)
                t_adp = torch.cat([x[4] for x in chunk], dim=0).to(device)
                s_proj = students[ROLE_NAMES[r]].encode_state(z_c, xs_c)
                s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                q = students[ROLE_NAMES[r]].score_actions(s_rep, a_flat)
                q_wp, q_adp = q[:, 0], q[:, 1]
                l_wp = F.smooth_l1_loss(q_wp, t_wp, beta=0.1)
                l_adp = F.smooth_l1_loss(q_adp, t_adp, beta=0.5)
                kl_wp = torch.tensor(0.0, device=device)
                kl_adp = torch.tensor(0.0, device=device)
                valid_kl = 0
                off = 0
                for ln in act_lens:
                    if ln > 1:
                        qs = q_wp[off : off + ln] / 0.08
                        ts = t_wp[off : off + ln] / 0.08
                        kl_wp = kl_wp + F.kl_div(F.log_softmax(qs, dim=-1), F.softmax(ts, dim=-1), reduction="batchmean")
                        qs2 = q_adp[off : off + ln] / 0.15
                        ts2 = t_adp[off : off + ln] / 0.15
                        kl_adp = kl_adp + F.kl_div(F.log_softmax(qs2, dim=-1), F.softmax(ts2, dim=-1), reduction="batchmean")
                        valid_kl += 1
                    off += ln
                kl_wp = kl_wp / max(1, valid_kl)
                kl_adp = kl_adp / max(1, valid_kl)
                loss = 1.5 * l_wp + 0.35 * l_adp + 1.2 * kl_wp + 0.25 * kl_adp
                (loss / num_chunks).backward()
                total_loss += float(loss.item())
                n_chunks += 1
            torch.nn.utils.clip_grad_norm_(students[ROLE_NAMES[r]].parameters(), 1.0)
            optimizer.step()
            scheduler.step()
            step_count += 1
            if step_count % args.log_every == 0:
                print(
                    f"[distill] steps={step_count} samples={samples_seen} deals={deals_started} "
                    f"role={ROLE_NAMES[r]} loss={total_loss / max(1, n_chunks):.4f} "
                    f"lr={scheduler.get_last_lr()[0]:.2e} elapsed={time.time() - t_start:.0f}s"
                )

    while step_count < args.max_steps:
        obs_list = []
        for e in range(args.envs):
            if episode_done[e]:
                d = deals_started
                deals_started += 1
                seed0 = 0x1234567890ABCDEF ^ (args.seed * 0x9E3779B97F4A7C15 + (d + 1) * 0xD6E8FEB86659FD93)
                seed1 = 0xFEDCBA0987654321 ^ (args.seed * 0xBF58476D1CE4E5B9 + (d + 1) * 0x94D049BB133111EB)
                rc = 0
                for retry in range(4):
                    rc = pool.reset(e, seed0 + retry * 7, seed1 + retry * 13, 0)
                    if rc == 0:
                        break
                if rc != 0:
                    continue
                episode_done[e] = False
                episode_steps[e] = 0
                r = np.random.rand()
                if step_count < dagger_start_step:
                    episode_mode[e] = 0 if r < 0.60 else (1 if r < 0.80 else 2)
                else:
                    # DAgger mix: 45% teacher selfplay, 25% student selfplay, 30% teacher vs bots
                    if r < 0.45:
                        episode_mode[e] = 0
                    elif r < 0.70:
                        episode_mode[e] = 3
                    elif r < 0.85:
                        episode_mode[e] = 1
                    else:
                        episode_mode[e] = 2
            obs_list.append((e, pool.get_obs(e)))

        batch_input = [(obs["role"], obs) for _, obs in obs_list]
        q_wp_list, q_adp_list = build_teacher_batch(batch_input, teachers_wp, teachers_adp, device)

        # Batch student rollout actions for DAgger environments (mode == 3)
        student_action_by_env = {}
        dagger_by_role = {0: [], 1: [], 2: []}
        for idx, (e, obs) in enumerate(obs_list):
            if episode_mode[e] == 3:
                dagger_by_role[obs["role"]].append(idx)
        for role in (0, 1, 2):
            idxs = dagger_by_role[role]
            if not idxs:
                continue
            z_b = torch.stack([torch.from_numpy(obs_list[i][1]["z"]) for i in idxs], dim=0).to(device)
            xs_b = torch.stack([torch.from_numpy(state_x(obs_list[i][1], "ext")) for i in idxs], dim=0).to(device)
            act_lens = [obs_list[i][1]["actions_ext"].shape[0] for i in idxs]
            a_flat = torch.cat([torch.from_numpy(obs_list[i][1]["actions_ext"]) for i in idxs], dim=0).to(device)
            with torch.no_grad():
                s_proj = students[ROLE_NAMES[role]].encode_state(z_b, xs_b)
                s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                q = students[ROLE_NAMES[role]].score_actions(s_rep, a_flat)
                score = q[:, 0] + 0.08 * torch.tanh(q[:, 1] * 0.25)
            off = 0
            for idx, ln in zip(idxs, act_lens):
                e = obs_list[idx][0]
                student_action_by_env[e] = int(torch.argmax(score[off : off + ln]).item())
                off += ln

        for idx, (e, obs) in enumerate(obs_list):
            role = obs["role"]
            seat = obs["seat"]
            xs = state_x(obs, "ext")
            q_wp_t = q_wp_list[idx]
            q_adp_t = q_adp_list[idx]
            mode = episode_mode[e]
            if mode == 1 and seat == 2:
                action = pool.bot_action(e, 0, 2000 + e * 31 + episode_steps[e] * 17)
            elif mode == 2 and seat == 2:
                action = pool.bot_action(e, 1, 2000 + e * 31 + episode_steps[e] * 17)
            elif mode == 3:
                if np.random.rand() < args.epsilon:
                    action = int(np.random.randint(obs["actions_dz"].shape[0]))
                else:
                    action = student_action_by_env[e]
            else:
                action = int(torch.argmax(q_wp_t).item())
                if np.random.rand() < args.epsilon:
                    action = int(np.random.randint(obs["actions_dz"].shape[0]))

            buffers[role].append((
                torch.from_numpy(obs["z"]),
                torch.from_numpy(xs),
                torch.from_numpy(obs["actions_ext"]),
                q_wp_t.clone(),
                q_adp_t.clone(),
            ))
            samples_seen += 1
            done, _, _, _ = pool.step(e, action)
            episode_steps[e] += 1
            if done or episode_steps[e] > 160:
                episode_done[e] = True

        # Flush all available batches
        flush_roles(args.max_steps)

        # Evaluation every eval_every steps
        if step_count > 0 and step_count % args.eval_every == 0 and len(eval_history) < step_count // args.eval_every:
            for r in ROLE_NAMES:
                students[r].eval()
            # Measure top-1 action agreement with teacher on ALL current states
            agree = total_eval = 0
            by_role = {0: [], 1: [], 2: []}
            for idx, (e, obs) in enumerate(obs_list):
                by_role[obs["role"]].append(idx)
            with torch.no_grad():
                for role in (0, 1, 2):
                    idxs = by_role[role]
                    if not idxs:
                        continue
                    z_b = torch.stack([torch.from_numpy(obs_list[i][1]["z"]) for i in idxs], dim=0).to(device)
                    xs_b = torch.stack([torch.from_numpy(state_x(obs_list[i][1], "ext")) for i in idxs], dim=0).to(device)
                    act_lens = [obs_list[i][1]["actions_ext"].shape[0] for i in idxs]
                    a_flat = torch.cat([torch.from_numpy(obs_list[i][1]["actions_ext"]) for i in idxs], dim=0).to(device)
                    s_proj = students[ROLE_NAMES[role]].encode_state(z_b, xs_b)
                    s_rep = torch.repeat_interleave(s_proj, torch.tensor(act_lens, device=device), dim=0)
                    q = students[ROLE_NAMES[role]].score_actions(s_rep, a_flat)
                    off = 0
                    for idx, ln in zip(idxs, act_lens):
                        s_arg = int(torch.argmax(q[off : off + ln, 0]).item())
                        t_arg = int(torch.argmax(q_wp_list[idx]).item())
                        agree += int(s_arg == t_arg)
                        total_eval += 1
                        off += ln
            w_e, n, w_a, ll_e, ll_a, fm_e, fm_a = quick_eval_vs_advanced(students, n_envs=32, deals=args.eval_deals, seed=20261215)
            for r in ROLE_NAMES:
                students[r].train()
            diff = (w_e - w_a) / n
            agree_rate = agree / max(1, total_eval)
            print(f"[distill-eval] step={step_count} agree={agree}/{total_eval} ({100 * agree_rate:.1f}%) "
                  f"dev-{n} student vs ADVANCED: {w_e}/{n} vs {w_a}/{n} "
                  f"({100 * diff:+.1f}pp) LL {ll_e}:{ll_a} FM {fm_e}:{fm_a}", flush=True)
            eval_history.append((step_count, w_e, w_a, agree, total_eval))
            ckpt_dir.mkdir(parents=True, exist_ok=True)
            torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, ckpt_dir / "student_distill_latest.pt")
            if (diff > best_wp_gain) or (diff == best_wp_gain and agree_rate > best_agree):
                best_wp_gain = diff
                best_agree = agree_rate
                torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, ckpt_dir / "student_distill.pt")
            if diff >= 0.14 and ll_e > ll_a and fm_e > fm_a:
                torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, ckpt_dir / f"student_distill_step{step_count}.pt")

        now = time.time()
        if now - last_log > 30:
            last_log = now
            print(f"[distill] alive steps={step_count} samples={samples_seen} deals={deals_started} elapsed={now - t_start:.0f}s", flush=True)

    ckpt_dir.mkdir(parents=True, exist_ok=True)
    out_path = ckpt_dir / "student_distill.pt"
    if not out_path.is_file():
        torch.save({r: students[r].state_dict() for r in ROLE_NAMES}, out_path)
    print(f"[distill] best saved at {out_path}")
    pool.close()
    if out_path.is_file():
        best_sd = torch.load(str(out_path), map_location=device, weights_only=False)
        for r in ROLE_NAMES:
            students[r].load_state_dict(best_sd[r])

    for r in ROLE_NAMES:
        students[r].eval()
    w_e, n, w_a, ll_e, ll_a, fm_e, fm_a = quick_eval_vs_advanced(students, n_envs=32, deals=100, seed=20261215)
    print(f"[distill-eval-final] dev-{n} best student vs ADVANCED: {w_e}/{n} vs {w_a}/{n} "
          f"({100 * (w_e - w_a) / n:+.1f}pp) LL {ll_e}:{ll_a} FM {fm_e}:{fm_a}", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", type=str, default=None, help="Training workdir (or DDZ_AI_WORKDIR env)")
    ap.add_argument("--teachers-dir", type=str, default=None, help="Directory holding douzero_WP/ and douzero_ADP/")
    ap.add_argument("--ckpt-dir", type=str, default=None, help="Output directory for student checkpoints")
    ap.add_argument("--envs", type=int, default=128)
    ap.add_argument("--batch-states", type=int, default=192)
    ap.add_argument("--max-steps", type=int, default=6000)
    ap.add_argument("--lr", type=float, default=1e-3)
    ap.add_argument("--seed", type=int, default=777)
    ap.add_argument("--epsilon", type=float, default=0.04)
    ap.add_argument("--log-every", type=int, default=100)
    ap.add_argument("--eval-every", type=int, default=600)
    ap.add_argument("--eval-deals", type=int, default=100)
    ap.add_argument("--resume", type=str, default="")
    args = ap.parse_args()
    train_distill(args)
