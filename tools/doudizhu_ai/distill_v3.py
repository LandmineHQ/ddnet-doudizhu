"""Stage 1 V3 Training: High-capacity dual-teacher (DouZero WP + ADP) online
distillation with DAgger rollouts, pairwise margin ranking, AlphaDou factorized
head warm-start, and DouZero+ public-masked opponent belief pretraining.

Uses multi-threaded C++ SimPoolV3 + PyTorch FP16 AMP on GPU.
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
from model import DDZNetV3, load_douzero_teacher, symlog
from paths import default_checkpoints_dir, default_teachers_dir
from sim_env import SimPoolV3

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]
MASK64 = 0xFFFFFFFFFFFFFFFF


def score_teacher_batch(obs_batch: dict, teachers_wp: dict, teachers_adp: dict, device: torch.device):
    """Evaluate DouZero WP and ADP teachers on all rows of a SimPoolV3 batch (GPU repeat_interleave)."""
    n = len(obs_batch["roles"])
    roles = obs_batch["roles"]
    x_dz = obs_batch["x_dz"]
    z_all = obs_batch["z"]
    ac = obs_batch["act_counts"]
    ao = obs_batch["act_offsets"]
    acts_dz = obs_batch["actions_dz"]

    q_wp = [None] * n
    q_adp = [None] * n
    for role in (0, 1, 2):
        idxs = np.where(roles == role)[0]
        if len(idxs) == 0:
            continue
        state_len = 319 if role == 0 else 430
        z_b = torch.from_numpy(z_all[idxs]).to(device, non_blocking=True)
        x_state_b = torch.from_numpy(x_dz[idxs, :state_len]).to(device, non_blocking=True)
        act_lens = [int(ac[i]) for i in idxs]
        rep = torch.tensor(act_lens, dtype=torch.long, device=device)
        a_flat = torch.from_numpy(
            np.concatenate([acts_dz[int(ao[i]) : int(ao[i]) + ln] for i, ln in zip(idxs, act_lens)], axis=0)
        ).to(device, non_blocking=True)
        x_in = torch.cat([torch.repeat_interleave(x_state_b, rep, dim=0), a_flat], dim=1)
        with torch.no_grad(), torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
            v_wp = teachers_wp[ROLE_NAMES[role]].forward_grouped(z_b, x_in, rep).float().cpu().numpy()
            v_adp = teachers_adp[ROLE_NAMES[role]].forward_grouped(z_b, x_in, rep).float().cpu().numpy()
        off = 0
        for i, ln in zip(idxs, act_lens):
            q_wp[i] = v_wp[off : off + ln]
            q_adp[i] = v_adp[off : off + ln]
            off += ln
    return q_wp, q_adp


@torch.no_grad()
def eval_v3_vs_douzero(
    students: dict,
    teachers_wp: dict,
    device: torch.device,
    deals: int = 200,
    seed: int = 20261215,
    batch_envs: int = 64,
    reveal_mode: int = 0,
):
    """Paired single-seat evaluation: 1x DDZNetV3 + 2x DouZero_WP vs 3x DouZero_WP."""
    for m in students.values():
        m.eval()
    pool = SimPoolV3(n_envs=batch_envs, num_threads=8)
    tasks = [(d, d % 3, dep) for d in range(deals) for dep in range(2)]
    outcomes = {}
    belief_correct = 0.0
    belief_total = 0.0
    belief_bce_sum = 0.0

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
        bm = np.ones(k, dtype=np.int32)  # deterministic bidding for exact paired comparison
        rc = pool.reset_batch(env_ids, s0, s1, rm, bm)
        if not np.all(rc == 0):
            raise RuntimeError(f"eval reset failed: {rc}")

        active = np.ones(k, dtype=bool)
        steps = np.zeros(k, dtype=np.int32)
        out = [None] * k

        while active.any():
            act_ids = np.where(active)[0].astype(np.int32)
            obs = pool.get_obs_v3_batch(act_ids, need_dz=True, need_oracle=False)
            chosen = np.zeros(len(act_ids), dtype=np.int32)

            st_by_role = {0: [], 1: [], 2: []}
            te_by_role = {0: [], 1: [], 2: []}
            for local_i, env_i in enumerate(act_ids):
                _, rot, dep = chunk[env_i]
                role = int(obs["roles"][local_i])
                if dep == 0 and int(obs["seats"][local_i]) == rot:
                    st_by_role[role].append(local_i)
                else:
                    te_by_role[role].append(local_i)

            for role in (0, 1, 2):
                s_idxs = st_by_role[role]
                if s_idxs:
                    s_arr = np.array(s_idxs, dtype=np.int64)
                    cards = torch.from_numpy(obs["cards"][s_arr]).to(device)
                    z = torch.from_numpy(obs["z"][s_arr]).to(device)
                    ctx = torch.from_numpy(obs["ctx"][s_arr]).to(device)
                    bmask = torch.from_numpy(obs["belief_mask"][s_arr]).to(device)
                    bknown = torch.from_numpy(obs["belief_known"][s_arr]).to(device)
                    al = [int(obs["act_counts"][i]) for i in s_idxs]
                    ao = [int(obs["act_offsets"][i]) for i in s_idxs]
                    af = torch.from_numpy(
                        np.concatenate([obs["actions_v3"][o : o + ln] for o, ln in zip(ao, al)], axis=0)
                    ).to(device)
                    with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                        sb, ss, blog, _ = students[ROLE_NAMES[role]].encode_state(cards, z, ctx, bmask, bknown)
                        rep = torch.tensor(al, dtype=torch.long, device=device)
                        q = students[ROLE_NAMES[role]].score_actions(
                            torch.repeat_interleave(sb, rep, dim=0),
                            torch.repeat_interleave(ss, rep, dim=0),
                            af,
                        )
                    q_f = q.float()
                    sc = DDZNetV3.decision_score(q_f)
                    off = 0
                    for li, ln in zip(s_idxs, al):
                        chosen[li] = int(torch.argmax(sc[off : off + ln]).item())
                        off += ln

                    # Track belief quality on uncertain slots
                    unk = (1.0 - bmask)
                    n_unk = float(unk.sum().item())
                    if n_unk > 0:
                        bt = torch.from_numpy(obs["belief_target"][s_arr]).to(device)
                        bce = F.binary_cross_entropy_with_logits(blog.float(), bt, reduction="none")
                        belief_bce_sum += float((bce * unk).sum().item())
                        pred_b = (blog.float() > 0.0).float()
                        belief_correct += float(((pred_b == bt).float() * unk).sum().item())
                        belief_total += n_unk

                t_idxs = te_by_role[role]
                if t_idxs:
                    t_arr = np.array(t_idxs, dtype=np.int64)
                    state_len = 319 if role == 0 else 430
                    z_b = torch.from_numpy(obs["z"][t_arr]).to(device)
                    al = [int(obs["act_counts"][i]) for i in t_idxs]
                    ao = [int(obs["act_offsets"][i]) for i in t_idxs]
                    xc = [np.broadcast_to(obs["x_dz"][i, :state_len], (ln, state_len)) for i, ln in zip(t_idxs, al)]
                    ac_dz = [obs["actions_dz"][o : o + ln] for o, ln in zip(ao, al)]
                    xin = torch.from_numpy(
                        np.concatenate([np.concatenate(xc, axis=0), np.concatenate(ac_dz, axis=0)], axis=1).copy()
                    ).to(device)
                    with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                        tv = teachers_wp[ROLE_NAMES[role]].forward_grouped(z_b, xin, al).float()
                    off = 0
                    for li, ln in zip(t_idxs, al):
                        chosen[li] = int(torch.argmax(tv[off : off + ln]).item())
                        off += ln

            done, ll_won, ll_delta, _, _, seat_deltas = pool.step_batch(act_ids, chosen, auto_double=False)
            for local_i, env_i in enumerate(act_ids):
                steps[env_i] += 1
                if done[local_i] or steps[env_i] > 180:
                    active[env_i] = False
                    ll = int(obs["landlords"][local_i])
                    out[env_i] = (ll, bool(ll_won[local_i]), int(seat_deltas[local_i, chunk[env_i][1]]))

        for i, (d, rot, dep) in enumerate(chunk):
            outcomes[(d, dep)] = out[i]

    pool.close()
    ws = wt = lls = llt = fms = fmt = 0
    ds_sum = dt_sum = 0.0
    for d in range(deals):
        rot = d % 3
        ll, w0, d0 = outcomes[(d, 0)]
        _, w1, d1 = outcomes[(d, 1)]
        cs = w0 if rot == ll else (not w0)
        ct = w1 if rot == ll else (not w1)
        ws += int(cs)
        wt += int(ct)
        ds_sum += d0
        dt_sum += d1
        if rot == ll:
            lls += int(cs)
            llt += int(ct)
        else:
            fms += int(cs)
            fmt += int(ct)
    return {
        "deals": deals,
        "w_student": ws,
        "w_teacher": wt,
        "diff_pp": 100.0 * (ws - wt) / deals,
        "ll_s": lls,
        "ll_t": llt,
        "fm_s": fms,
        "fm_t": fmt,
        "delta_diff": (ds_sum - dt_sum) / deals,
        "belief_bce": belief_bce_sum / max(1.0, belief_total),
        "belief_acc": 100.0 * belief_correct / max(1.0, belief_total),
    }


def train_distill_v3(args):
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    torch.backends.cudnn.benchmark = True
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    teachers_dir = pathlib.Path(args.teachers_dir) if args.teachers_dir else default_teachers_dir(args.workdir)
    ckpt_dir = pathlib.Path(args.ckpt_dir) if args.ckpt_dir else default_checkpoints_dir(args.workdir)
    ckpt_dir.mkdir(parents=True, exist_ok=True)

    print(f"[distill-v3] device={device} envs={args.envs} max_steps={args.max_steps} batch_states={args.batch_states} teachers={teachers_dir} ckpt_dir={ckpt_dir}", flush=True)

    teachers_wp = {r: load_douzero_teacher(str(teachers_dir / "douzero_WP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    teachers_adp = {r: load_douzero_teacher(str(teachers_dir / "douzero_ADP" / f"{r}.ckpt"), device, r) for r in ROLE_NAMES}
    for t in list(teachers_wp.values()) + list(teachers_adp.values()):
        for p in t.parameters():
            p.requires_grad_(False)

    students = {r: DDZNetV3(r).to(device) for r in ROLE_NAMES}
    if args.resume and pathlib.Path(args.resume).is_file():
        sd = torch.load(args.resume, map_location=device, weights_only=False)
        for r in ROLE_NAMES:
            students[r].load_state_dict(sd[r])
        print(f"[distill-v3] resumed from {args.resume}", flush=True)

    optimizers = {
        r: torch.optim.AdamW(students[r].parameters(), lr=args.lr, weight_decay=1e-4, betas=(0.9, 0.98))
        for r in ROLE_NAMES
    }
    train_roles = {1, 2} if args.roles == "farmers" else {0, 1, 2}
    steps_per_role = max(1, args.max_steps // len(train_roles))
    warmup_per_role = min(150, max(1, steps_per_role // 20))

    def lr_lambda(s: int) -> float:
        if s < warmup_per_role:
            return 0.1 + 0.9 * (s + 1) / warmup_per_role
        progress = min(1.0, (s - warmup_per_role) / max(1, steps_per_role - warmup_per_role))
        return 0.08 + 0.92 * 0.5 * (1.0 + np.cos(np.pi * progress))

    schedulers = {
        r: torch.optim.lr_scheduler.LambdaLR(optimizers[r], lr_lambda)
        for r in ROLE_NAMES
    }
    scaler = torch.amp.GradScaler("cuda", init_scale=1024.0, enabled=device.type == "cuda")

    pool = SimPoolV3(n_envs=args.envs, num_threads=args.threads)
    all_ids = np.arange(args.envs, dtype=np.int32)
    ep_done = np.ones(args.envs, dtype=bool)
    ep_steps = np.zeros(args.envs, dtype=np.int32)
    # 0=teacher_wp, 1=teacher_adp, 2=student_dagger, 3=mixed student+teacher
    ep_mode = np.zeros(args.envs, dtype=np.int32)
    ep_st_seat = np.zeros(args.envs, dtype=np.int32)
    ep_revealed = np.zeros(args.envs, dtype=bool)

    deals_started = 0
    samples_seen = 0
    step_count = 0
    dagger_start = max(1, args.max_steps // 5)
    t_start = time.time()
    last_log = t_start
    best_diff_pp = -999.0
    best_bce = 999.0
    next_eval_step = args.eval_every

    buffers = {0: [], 1: [], 2: []}

    def flush_role(role: int):
        nonlocal step_count
        rname = ROLE_NAMES[role]
        subset = buffers[role]
        buffers[role] = []
        opt = optimizers[rname]
        sched = schedulers[rname]
        model = students[rname]
        model.train()
        opt.zero_grad(set_to_none=True)

        chunk_sz = args.micro_batch
        num_chunks = (len(subset) + chunk_sz - 1) // chunk_sz
        stat_loss = stat_wp = stat_kl = stat_margin = stat_ev = stat_bel = 0.0

        for start in range(0, len(subset), chunk_sz):
            ch = subset[start : start + chunk_sz]
            cards = torch.from_numpy(np.stack([x[0] for x in ch])).to(device, non_blocking=True)
            z = torch.from_numpy(np.stack([x[1] for x in ch])).to(device, non_blocking=True)
            ctx = torch.from_numpy(np.stack([x[2] for x in ch])).to(device, non_blocking=True)
            bmask = torch.from_numpy(np.stack([x[3] for x in ch])).to(device, non_blocking=True)
            bknown = torch.from_numpy(np.stack([x[4] for x in ch])).to(device, non_blocking=True)
            btgt = torch.from_numpy(np.stack([x[5] for x in ch])).to(device, non_blocking=True)
            al = [x[6].shape[0] for x in ch]
            a_flat = torch.from_numpy(np.concatenate([x[6] for x in ch], axis=0)).to(device, non_blocking=True)
            t_wp = torch.from_numpy(np.concatenate([x[7] for x in ch], axis=0)).to(device, non_blocking=True)
            t_adp = torch.from_numpy(np.concatenate([x[8] for x in ch], axis=0)).to(device, non_blocking=True)
            has_teacher = [x[9] for x in ch]

            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=device.type == "cuda"):
                sb, ss, blog, _ = model.encode_state(cards, z, ctx, bmask, bknown)
                rep = torch.tensor(al, dtype=torch.long, device=device)
                q = model.score_actions(
                    torch.repeat_interleave(sb, rep, dim=0),
                    torch.repeat_interleave(ss, rep, dim=0),
                    a_flat,
                )

            # Compute losses in FP32 for exact numerical stability
            q_f = q.float()
            blog_f = blog.float()

            # 1. DouZero+ Opponent Belief BCE (strictly on uncertain slots)
            unk = 1.0 - bmask
            l_bel = (F.binary_cross_entropy_with_logits(blog_f, btgt, reduction="none") * unk).sum() / unk.sum().clamp_min(1.0)

            # 2. Orthogonal dual-teacher distillation (zero cross-head teacher conflict):
            #    - win_logit / pred_wp_val supervised cleanly on DouZero_WP (BCE + Huber + KL + Margin)
            #    - q_win, q_loss, pred_ev supervised cleanly on DouZero_ADP in DreamerV3 Symlog space (SmoothL1 + KL + Margin)
            win_logit = q_f[:, 0]
            q_win = q_f[:, 1]
            q_loss = q_f[:, 2]
            pw = torch.sigmoid(win_logit)
            pred_wp_val = 2.0 * pw - 1.0
            pred_ev = pw * q_win + (1.0 - pw) * q_loss
            pred_ev_sym = symlog(pred_ev)
            t_adp_sym = symlog(t_adp)

            # Build per-action teacher validity mask
            t_mask_list = [1.0 if ht else 0.0 for ht, ln in zip(has_teacher, al) for _ in range(ln)]
            t_mask = torch.tensor(t_mask_list, dtype=torch.float32, device=device)
            t_denom = t_mask.sum().clamp_min(1.0)

            p_tgt = torch.clamp((t_wp + 1.0) * 0.5, 0.005, 0.995)
            l_wp_bce = (F.binary_cross_entropy_with_logits(win_logit, p_tgt, reduction="none") * t_mask).sum() / t_denom
            l_wp_huber = (F.smooth_l1_loss(pred_wp_val, t_wp, reduction="none", beta=0.08) * t_mask).sum() / t_denom
            l_ev_sym = (F.smooth_l1_loss(pred_ev_sym, t_adp_sym, reduction="none", beta=0.25) * t_mask).sum() / t_denom
            l_ev_lin = (F.smooth_l1_loss(pred_ev, t_adp, reduction="none", beta=0.8) * t_mask).sum() / t_denom
            l_ev = 1.6 * l_ev_sym + 0.35 * l_ev_lin

            # Symlog-space conditional prior anchoring q_win >= +1 and q_loss <= -1 up to 12x
            qw_prior = torch.clamp(1.0 + 0.70 * F.relu(t_adp), 1.0, 12.0)
            ql_prior = torch.clamp(-1.0 - 0.70 * F.relu(-t_adp), -12.0, -1.0)
            l_prior = (
                (F.smooth_l1_loss(symlog(q_win), symlog(qw_prior), reduction="none", beta=0.25)
                 + F.smooth_l1_loss(symlog(q_loss), symlog(ql_prior), reduction="none", beta=0.25)) * t_mask
            ).sum() / t_denom

            # Vectorized padded per-state Softmax KL + Orthogonal Pairwise Margin Ranking
            bsz = len(al)
            max_a = max(al)
            valid_2d = torch.zeros((bsz, max_a), dtype=torch.bool, device=device)
            row_idx = []
            col_idx = []
            for bi, ln in enumerate(al):
                row_idx.extend([bi] * ln)
                col_idx.extend(range(ln))
            r_t = torch.tensor(row_idx, dtype=torch.long, device=device)
            c_t = torch.tensor(col_idx, dtype=torch.long, device=device)
            valid_2d[r_t, c_t] = True

            pv_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
            tv_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
            pe_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
            te_2d = torch.full((bsz, max_a), -1e9, dtype=torch.float32, device=device)
            pv_2d[r_t, c_t] = pred_wp_val
            tv_2d[r_t, c_t] = t_wp
            pe_2d[r_t, c_t] = pred_ev_sym
            te_2d[r_t, c_t] = t_adp_sym

            multi_mask = torch.tensor(
                [1.0 if (ht and ln > 1) else 0.0 for ht, ln in zip(has_teacher, al)],
                dtype=torch.float32,
                device=device,
            )
            multi_denom = multi_mask.sum().clamp_min(1.0)

            log_ps_wp = F.log_softmax(pv_2d / 0.08, dim=-1)
            log_pt_wp = F.log_softmax(tv_2d / 0.08, dim=-1)
            pt_wp = log_pt_wp.exp()
            kl_wp = (torch.where(valid_2d, pt_wp * (log_pt_wp - log_ps_wp), torch.zeros_like(pt_wp)).sum(dim=-1) * multi_mask).sum() / multi_denom

            log_ps_ev = F.log_softmax(pe_2d / 0.16, dim=-1)
            log_pt_ev = F.log_softmax(te_2d / 0.16, dim=-1)
            pt_ev = log_pt_ev.exp()
            kl_ev = (torch.where(valid_2d, pt_ev * (log_pt_ev - log_ps_ev), torch.zeros_like(pt_ev)).sum(dim=-1) * multi_mask).sum() / multi_denom

            # Pairwise margin ranking on WP head (pure DouZero_WP) AND EV head (pure Symlog DouZero_ADP)
            wp_best_idx = tv_2d.argmax(dim=-1, keepdim=True)
            t_wp_gap = torch.where(valid_2d, tv_2d.gather(1, wp_best_idx) - tv_2d, torch.zeros_like(tv_2d))
            p_wp_gap = torch.where(valid_2d, pv_2d.gather(1, wp_best_idx) - pv_2d, torch.zeros_like(pv_2d))
            wp_sub = (valid_2d & (t_wp_gap > 0.015)).float() * multi_mask.unsqueeze(1)
            margin_wp = (F.relu(t_wp_gap.clamp_max(0.25) - p_wp_gap) * wp_sub).sum() / wp_sub.sum().clamp_min(1.0)

            ev_best_idx = te_2d.argmax(dim=-1, keepdim=True)
            t_ev_gap = torch.where(valid_2d, te_2d.gather(1, ev_best_idx) - te_2d, torch.zeros_like(te_2d))
            p_ev_gap = torch.where(valid_2d, pe_2d.gather(1, ev_best_idx) - pe_2d, torch.zeros_like(pe_2d))
            ev_sub = (valid_2d & (t_ev_gap > 0.025)).float() * multi_mask.unsqueeze(1)
            margin_ev = (F.relu(t_ev_gap.clamp_max(0.35) - p_ev_gap) * ev_sub).sum() / ev_sub.sum().clamp_min(1.0)

            margin_loss = margin_wp + 0.65 * margin_ev
            loss = (
                1.4 * l_wp_bce
                + 2.0 * l_wp_huber
                + 1.0 * kl_wp
                + 2.5 * margin_wp
                + 0.9 * l_ev
                + 0.65 * kl_ev
                + 1.6 * margin_ev
                + 0.18 * l_prior
                + 1.0 * l_bel
            )
            scaler.scale(loss / num_chunks).backward()
            stat_loss += float(loss.item())
            stat_wp += float(l_wp_bce.item())
            stat_kl += float(kl_wp.item())
            stat_margin += float(margin_loss.item())
            stat_ev += float(l_ev.item())
            stat_bel += float(l_bel.item())

        scaler.unscale_(opt)
        torch.nn.utils.clip_grad_norm_(model.parameters(), 1.5)
        old_scale = scaler.get_scale()
        scaler.step(opt)
        scaler.update()
        if scaler.get_scale() >= old_scale:
            sched.step()
        step_count += 1

        if step_count % args.log_every == 0 or step_count == 1:
            d = max(1, num_chunks)
            sps = samples_seen / max(1e-3, time.time() - t_start)
            print(
                f"[distill-v3] step={step_count}/{args.max_steps} role={rname:13s} "
                f"loss={stat_loss/d:.4f} wp={stat_wp/d:.4f} kl={stat_kl/d:.4f} "
                f"mrg={stat_margin/d:.4f} ev={stat_ev/d:.4f} bel={stat_bel/d:.4f} "
                f"lr={sched.get_last_lr()[0]:.2e} samples={samples_seen} ({sps:.0f}/s) "
                f"elapsed={time.time()-t_start:.0f}s",
                flush=True,
            )

    while step_count < args.max_steps:
        # Reset finished environments in one parallel C++ batch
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
                s0s[j] = (0x1234567890ABCDEF ^ (args.seed * 0x9E3779B97F4A7C15 + (d + 1) * 0xD6E8FEB86659FD93)) & MASK64
                s1s[j] = (0xFEDCBA0987654321 ^ (args.seed * 0xBF58476D1CE4E5B9 + (d + 1) * 0x94D049BB133111EB)) & MASK64
                rev = 1 if np.random.rand() < args.reveal_frac else 0
                rms[j] = rev
                ep_revealed[e] = bool(rev)
                r = np.random.rand()
                if step_count < dagger_start:
                    ep_mode[e] = 0 if r < 0.50 else 1
                else:
                    if r < 0.25:
                        ep_mode[e] = 0
                    elif r < 0.50:
                        ep_mode[e] = 1
                    elif r < 0.85:
                        ep_mode[e] = 2
                    else:
                        ep_mode[e] = 3
                        ep_st_seat[e] = int(np.random.randint(3))
            rcs = pool.reset_batch(reset_ids, s0s, s1s, rms, bms)
            for e, rc in zip(reset_ids, rcs):
                if rc == 0:
                    ep_done[e] = False
                    ep_steps[e] = 0

        active_ids = np.where(~ep_done)[0].astype(np.int32)
        if len(active_ids) == 0:
            continue

        obs = pool.get_obs_v3_batch(active_ids, need_dz=True, need_oracle=False)
        q_wp_list, q_adp_list = score_teacher_batch(obs, teachers_wp, teachers_adp, device)

        # Compute batched student actions for DAgger environments
        student_act = {}
        dag_by_role = {0: [], 1: [], 2: []}
        for li, e in enumerate(active_ids):
            m = int(ep_mode[e])
            if m == 2 or (m == 3 and int(obs["seats"][li]) == int(ep_st_seat[e])):
                dag_by_role[int(obs["roles"][li])].append(li)
        with torch.no_grad():
            for role in (0, 1, 2):
                lis = dag_by_role[role]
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
                sc = DDZNetV3.decision_score(q.float())
                off = 0
                for li, ln in zip(lis, al):
                    student_act[li] = int(torch.argmax(sc[off : off + ln]).item())
                    off += ln

        chosen = np.empty(len(active_ids), dtype=np.int32)
        for li, e in enumerate(active_ids):
            role = int(obs["roles"][li])
            ln = int(obs["act_counts"][li])
            o = int(obs["act_offsets"][li])
            qwp = q_wp_list[li]
            qadp = q_adp_list[li]
            m = int(ep_mode[e])
            if np.random.rand() < args.epsilon:
                act = int(np.random.randint(ln))
            elif li in student_act:
                act = student_act[li]
            elif m == 1:
                act = int(np.argmax(qadp))
            else:
                act = int(np.argmax(qwp))
            chosen[li] = act

            # Keep action supervision active on revealed farmer states too so the
            # revealed-hand feature slices stay calibrated in-distribution.
            use_teacher = True
            if role in train_roles:
                buffers[role].append((
                    obs["cards"][li].copy(),
                    obs["z"][li].copy(),
                    obs["ctx"][li].copy(),
                    obs["belief_mask"][li].copy(),
                    obs["belief_known"][li].copy(),
                    obs["belief_target"][li].copy(),
                    obs["actions_v3"][o : o + ln].copy(),
                    qwp.copy(),
                    qadp.copy(),
                    use_teacher,
                ))
            samples_seen += 1

        done, _, _, _, _, _ = pool.step_batch(active_ids, chosen, auto_double=True)
        for li, e in enumerate(active_ids):
            ep_steps[e] += 1
            if done[li] or ep_steps[e] > 160:
                ep_done[e] = True

        for role in (0, 1, 2):
            if step_count >= args.max_steps:
                break
            if role in train_roles and len(buffers[role]) >= args.batch_states:
                flush_role(role)

        if step_count >= next_eval_step or step_count >= args.max_steps:
            next_eval_step = ((step_count // args.eval_every) + 1) * args.eval_every
            ev = eval_v3_vs_douzero(
                students, teachers_wp, device, deals=args.eval_deals, seed=20261215, batch_envs=64, reveal_mode=0
            )
            ev_adp = eval_v3_vs_douzero(
                students, teachers_adp, device, deals=args.eval_deals, seed=20261215, batch_envs=64, reveal_mode=0
            )
            ev_rev = eval_v3_vs_douzero(
                students, teachers_wp, device, deals=max(80, args.eval_deals // 2), seed=20261215, batch_envs=64, reveal_mode=1
            )
            print(
                f"[distill-v3-eval] step={step_count} vs WP: {ev['w_student']}/{ev['deals']} ({ev['diff_pp']:+.1f}pp "
                f"LL {ev['ll_s']}:{ev['ll_t']} FM {ev['fm_s']}:{ev['fm_t']} d={ev['delta_diff']:+.1f}) | "
                f"vs ADP: {ev_adp['w_student']}/{ev_adp['deals']} ({ev_adp['diff_pp']:+.1f}pp "
                f"LL {ev_adp['ll_s']}:{ev_adp['ll_t']} FM {ev_adp['fm_s']}:{ev_adp['fm_t']} d={ev_adp['delta_diff']:+.1f}) | "
                f"rev={ev_rev['diff_pp']:+.1f}pp | bel={ev['belief_acc']:.1f}%",
                flush=True,
            )
            out_name = args.out_name
            out_latest = out_name.replace(".pt", "_latest.pt") if out_name.endswith(".pt") else (out_name + "_latest.pt")
            payload = {r: students[r].state_dict() for r in ROLE_NAMES}
            payload["meta"] = {"step": step_count, "eval": ev, "eval_adp": ev_adp, "eval_rev": ev_rev, "arch": "DDZNetV3"}
            torch.save(payload, ckpt_dir / out_latest)
            comp = 0.50 * ev["diff_pp"] + 0.50 * ev_adp["diff_pp"] + 0.25 * ev_rev["diff_pp"] + 0.15 * ev_adp["delta_diff"]
            if (comp > best_diff_pp) or (comp == best_diff_pp and ev["belief_bce"] < best_bce):
                best_diff_pp = comp
                best_bce = ev["belief_bce"]
                torch.save(payload, ckpt_dir / out_name)
                print(
                    f"[distill-v3-eval] NEW BEST saved -> {ckpt_dir / out_name} "
                    f"(comp={comp:+.2f} wp={ev['diff_pp']:+.1f}pp adp={ev_adp['diff_pp']:+.1f}pp d_adp={ev_adp['delta_diff']:+.1f})",
                    flush=True,
                )

        now = time.time()
        if now - last_log > 60:
            last_log = now
            print(
                f"[distill-v3] heartbeat step={step_count}/{args.max_steps} deals={deals_started} "
                f"samples={samples_seen} elapsed={now-t_start:.0f}s",
                flush=True,
            )

    pool.close()
    print(f"[distill-v3] DONE best_diff_pp={best_diff_pp:+.1f}pp best_bce={best_bce:.4f} elapsed={time.time()-t_start:.0f}s", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", type=str, default=None)
    ap.add_argument("--teachers-dir", type=str, default=None)
    ap.add_argument("--ckpt-dir", type=str, default=None)
    ap.add_argument("--envs", type=int, default=256)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--batch-states", type=int, default=192)
    ap.add_argument("--micro-batch", type=int, default=96)
    ap.add_argument("--max-steps", type=int, default=24000)
    ap.add_argument("--lr", type=float, default=8e-4)
    ap.add_argument("--epsilon", type=float, default=0.04)
    ap.add_argument("--reveal-frac", type=float, default=0.10)
    ap.add_argument("--log-every", type=int, default=150)
    ap.add_argument("--eval-every", type=int, default=3000)
    ap.add_argument("--eval-deals", type=int, default=200)
    ap.add_argument("--seed", type=int, default=2026)
    ap.add_argument("--resume", type=str, default="")
    ap.add_argument("--roles", type=str, default="all", choices=["all", "farmers"])
    ap.add_argument("--out-name", type=str, default="ddz_v3_distill.pt")
    train_distill_v3(ap.parse_args())
