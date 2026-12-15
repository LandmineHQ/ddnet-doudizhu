"""Train Phase 2 decision heads (BID / ROB / REVEAL / DOUBLE) from C++ counterfactual rollouts.

Reads binary datasets written by `doudizhu_phase2_datagen` (magic "DDZP2D01") and trains
compact residual MLPs (`PhaseDecisionNet`) with joint absolute EV + pairwise counterfactual
advantage + calibrated win-probability (BCE) losses.
"""

from __future__ import annotations

import argparse
import pathlib
import struct
import sys
from typing import List, Tuple

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from model import PHASE_HIDDEN_DIM, PHASE_NAMES, PHASE_SPECS, PhaseDecisionNet


def load_dataset(path: pathlib.Path) -> dict:
    raw = path.read_bytes()
    if len(raw) < 24 or raw[:8] != b"DDZP2D01":
        raise ValueError(f"Invalid dataset magic/size: {path}")
    stage_id, feat_dim, num_actions, num_samples = struct.unpack("<IIII", raw[8:24])
    stride = feat_dim + num_actions * 3 + 4
    expected_bytes = 24 + num_samples * stride * 4
    if len(raw) != expected_bytes:
        raise ValueError(f"Dataset size mismatch in {path}: got {len(raw)} expected {expected_bytes}")
    arr = np.frombuffer(raw, dtype="<f4", offset=24).reshape(num_samples, stride).copy()
    o0 = feat_dim
    o1 = o0 + num_actions
    o2 = o1 + num_actions
    o3 = o2 + num_actions
    return {
        "stage_id": stage_id,
        "stage": PHASE_NAMES[stage_id],
        "feat_dim": feat_dim,
        "num_actions": num_actions,
        "features": arr[:, :o0],
        "ev": arr[:, o0:o1],
        "wp": arr[:, o1:o2],
        "legal": arr[:, o2:o3],
        "meta": arr[:, o3 : o3 + 4],
    }


def select_action_np(stage: str, ev: np.ndarray, wp: np.ndarray, legal: np.ndarray, wp_bonus: float = 0.8) -> np.ndarray:
    """Exact replica of C++ bot.cpp action selection rules for offline validation."""
    n, num_a = ev.shape
    if stage == "bid":
        scores = ev + wp_bonus * (wp - 0.5)
        scores = np.where(legal > 0.5, scores, -1e9)
        return np.argmax(scores, axis=1)
    if stage == "rob":
        s0 = ev[:, 0] + wp_bonus * (wp[:, 0] - 0.5)
        s1 = ev[:, 1] + wp_bonus * (wp[:, 1] - 0.5)
        return ((s1 > s0 + 0.30) & (ev[:, 1] > ev[:, 0] + 0.30)).astype(np.int64)
    if stage == "reveal":
        s0 = ev[:, 0] + wp_bonus * (wp[:, 0] - 0.5)
        s1 = ev[:, 1] + wp_bonus * (wp[:, 1] - 0.5)
        do_rev = (s1 > s0 + 0.80) & (ev[:, 1] > ev[:, 0] + 0.80) & (wp[:, 1] >= 0.65)
        return do_rev.astype(np.int64)
    if stage == "double":
        do_dbl = (ev[:, 1] > ev[:, 0] + 0.50) & (wp[:, 1] >= 0.58)
        return do_dbl.astype(np.int64)
    raise ValueError(f"unknown stage {stage}")


def compute_loss(
    stage: str,
    out: torch.Tensor,
    ev_t: torch.Tensor,
    wp_t: torch.Tensor,
    legal_t: torch.Tensor,
    sample_w: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    num_a = ev_t.size(1)
    pred_ev = out[:, 0::2]
    pred_wp_logit = out[:, 1::2]

    mask = legal_t * sample_w.unsqueeze(1)
    denom = mask.sum().clamp_min(1.0)

    # Unbiased MSE + outlier-robust SmoothL1 on absolute counterfactual EV
    mse = (pred_ev - ev_t) ** 2
    huber = F.smooth_l1_loss(pred_ev, ev_t, reduction="none", beta=6.0)
    ev_abs = ((0.65 * mse + 0.35 * huber) * mask).sum() / denom

    # Pairwise counterfactual advantage loss (shared-deal noise cancels!)
    pair_loss = torch.zeros((), device=out.device)
    if num_a == 2:
        p_diff = pred_ev[:, 1] - pred_ev[:, 0]
        t_diff = ev_t[:, 1] - ev_t[:, 0]
        pair_w = (legal_t[:, 0] * legal_t[:, 1] * sample_w)
        p_mse = (p_diff - t_diff) ** 2
        p_hub = F.smooth_l1_loss(p_diff, t_diff, reduction="none", beta=4.0)
        pair_loss = ((0.65 * p_mse + 0.35 * p_hub) * pair_w).sum() / pair_w.sum().clamp_min(1.0)
    else:
        # Compare every legal non-zero bid against pass (0) and adjacent legal bids
        total_pair = torch.zeros((), device=out.device)
        total_w = torch.zeros((), device=out.device)
        for i in range(num_a):
            for j in range(i + 1, num_a):
                pw = legal_t[:, i] * legal_t[:, j] * sample_w
                p_diff = pred_ev[:, j] - pred_ev[:, i]
                t_diff = ev_t[:, j] - ev_t[:, i]
                p_err = 0.65 * (p_diff - t_diff) ** 2 + 0.35 * F.smooth_l1_loss(p_diff, t_diff, reduction="none", beta=4.0)
                total_pair = total_pair + (p_err * pw).sum()
                total_w = total_w + pw.sum()
        pair_loss = total_pair / total_w.clamp_min(1.0)

    # Calibrated win-probability BCE
    wp_bce = (F.binary_cross_entropy_with_logits(pred_wp_logit, wp_t, reduction="none") * mask).sum() / denom

    adv_weight = 1.0 if stage in ("double", "reveal") else 0.75
    total = ev_abs + adv_weight * pair_loss + 2.0 * wp_bce
    return total, ev_abs + adv_weight * pair_loss, wp_bce


def evaluate_val(model: nn.Module, stage: str, val_ds: dict, device: torch.device) -> dict:
    model.eval()
    x = torch.from_numpy(val_ds["features"]).to(device)
    ev_t = torch.from_numpy(val_ds["ev"]).to(device)
    wp_t = torch.from_numpy(val_ds["wp"]).to(device)
    legal_t = torch.from_numpy(val_ds["legal"]).to(device)
    w_t = torch.ones(x.size(0), device=device)

    with torch.no_grad():
        out = model(x)
        loss, ev_loss, wp_loss = compute_loss(stage, out, ev_t, wp_t, legal_t, w_t)
        out_np = out.cpu().numpy()

    pred_ev = out_np[:, 0::2]
    pred_wp = 1.0 / (1.0 + np.exp(-np.clip(out_np[:, 1::2], -30.0, 30.0)))
    ev_true = val_ds["ev"]
    wp_true = val_ds["wp"]
    legal = val_ds["legal"]
    base_act = np.clip(val_ds["meta"][:, 1].astype(np.int64), 0, ev_true.shape[1] - 1)
    idx = np.arange(len(ev_true))

    chosen = select_action_np(stage, pred_ev, pred_wp, legal)
    oracle_scores = np.where(legal > 0.5, ev_true, -1e9)
    oracle_act = np.argmax(oracle_scores, axis=1)

    model_ev = float(ev_true[idx, chosen].mean())
    base_ev = float(ev_true[idx, base_act].mean())
    oracle_ev = float(ev_true[idx, oracle_act].mean())
    model_wp = float(wp_true[idx, chosen].mean())
    base_wp = float(wp_true[idx, base_act].mean())

    # Also compute EV gain broken down by 3xEXPERT vs 1xEXPERT+2xADV
    is_mix = val_ds["meta"][:, 0] > 0.5
    mix_gain = float((ev_true[idx, chosen] - ev_true[idx, base_act])[is_mix].mean()) if is_mix.any() else 0.0
    sym_gain = float((ev_true[idx, chosen] - ev_true[idx, base_act])[~is_mix].mean()) if (~is_mix).any() else 0.0

    # Action distribution
    counts = [int((chosen == a).sum()) for a in range(ev_true.shape[1])]
    base_counts = [int((base_act == a).sum()) for a in range(ev_true.shape[1])]

    return {
        "loss": float(loss.item()),
        "ev_loss": float(ev_loss.item()),
        "wp_loss": float(wp_loss.item()),
        "model_ev": model_ev,
        "base_ev": base_ev,
        "ev_gain": model_ev - base_ev,
        "mix_gain": mix_gain,
        "sym_gain": sym_gain,
        "oracle_ev": oracle_ev,
        "model_wp": model_wp,
        "base_wp": base_wp,
        "wp_gain": model_wp - base_wp,
        "counts": counts,
        "base_counts": base_counts,
    }


def train_stage(
    stage: str,
    data_paths: List[pathlib.Path],
    data_weights: List[float],
    ckpt_path: pathlib.Path,
    epochs: int,
    batch_size: int,
    lr: float,
    weight_decay: float,
    dropout: float,
    seed: int,
) -> None:
    torch.manual_seed(seed)
    np.random.seed(seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")

    in_dim, out_dim = PHASE_SPECS[stage]
    num_actions = out_dim // 2

    train_feats, train_ev, train_wp, train_legal, train_meta, train_w = [], [], [], [], [], []
    val_feats, val_ev, val_wp, val_legal, val_meta = [], [], [], [], []

    for i, (p, w) in enumerate(zip(data_paths, data_weights)):
        ds = load_dataset(p)
        assert ds["stage"] == stage, f"{p}: expected stage {stage}, got {ds['stage']}"
        assert ds["feat_dim"] == in_dim, f"{p}: expected feat_dim {in_dim}, got {ds['feat_dim']}"
        assert ds["num_actions"] == num_actions
        n = len(ds["features"])
        rng = np.random.default_rng(seed + i * 97)
        perm = rng.permutation(n)
        n_val = max(256, int(0.10 * n))
        val_idx = perm[:n_val]
        trn_idx = perm[n_val:]

        train_feats.append(ds["features"][trn_idx])
        train_ev.append(ds["ev"][trn_idx])
        train_wp.append(ds["wp"][trn_idx])
        train_legal.append(ds["legal"][trn_idx])
        train_meta.append(ds["meta"][trn_idx])
        train_w.append(np.full(len(trn_idx), float(w), dtype=np.float32))

        # Keep validation strictly on the latest distribution (last dataset) if multiple rounds
        if i == len(data_paths) - 1:
            val_feats.append(ds["features"][val_idx])
            val_ev.append(ds["ev"][val_idx])
            val_wp.append(ds["wp"][val_idx])
            val_legal.append(ds["legal"][val_idx])
            val_meta.append(ds["meta"][val_idx])

    trn_x = np.concatenate(train_feats, axis=0)
    trn_ev = np.concatenate(train_ev, axis=0)
    trn_wp = np.concatenate(train_wp, axis=0)
    trn_legal = np.concatenate(train_legal, axis=0)
    trn_w = np.concatenate(train_w, axis=0)

    val_ds = {
        "features": np.concatenate(val_feats, axis=0),
        "ev": np.concatenate(val_ev, axis=0),
        "wp": np.concatenate(val_wp, axis=0),
        "legal": np.concatenate(val_legal, axis=0),
        "meta": np.concatenate(val_meta, axis=0),
    }

    print(
        f"[train-p2] stage={stage} device={device} train={len(trn_x)} val={len(val_ds['features'])} "
        f"in_dim={in_dim} out_dim={out_dim} epochs={epochs} lr={lr} wd={weight_decay} dropout={dropout}"
    )

    model = PhaseDecisionNet(in_dim, out_dim, PHASE_HIDDEN_DIM, dropout=dropout).to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=lr, weight_decay=weight_decay)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=epochs, eta_min=lr * 0.05)

    tx = torch.from_numpy(trn_x).to(device)
    tev = torch.from_numpy(trn_ev).to(device)
    twp = torch.from_numpy(trn_wp).to(device)
    tleg = torch.from_numpy(trn_legal).to(device)
    tw = torch.from_numpy(trn_w).to(device)

    best_loss = float("inf")
    best_state = None
    best_metrics = None
    n_trn = tx.size(0)

    for epoch in range(1, epochs + 1):
        model.train()
        perm = torch.randperm(n_trn, device=device)
        for start in range(0, n_trn, batch_size):
            b = perm[start : start + batch_size]
            opt.zero_grad(set_to_none=True)
            out = model(tx[b])
            loss, _, _ = compute_loss(stage, out, tev[b], twp[b], tleg[b], tw[b])
            loss.backward()
            torch.nn.utils.clip_grad_norm_(model.parameters(), 2.0)
            opt.step()
        sched.step()

        metrics = evaluate_val(model, stage, val_ds, device)
        if metrics["loss"] < best_loss:
            best_loss = metrics["loss"]
            best_state = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}
            best_metrics = metrics
        if epoch == 1 or epoch % 5 == 0 or epoch == epochs:
            print(
                f"  epoch={epoch:02d} val_loss={metrics['loss']:.4f} "
                f"ev={metrics['model_ev']:+.3f} (base={metrics['base_ev']:+.3f}, gain={metrics['ev_gain']:+.3f}, "
                f"mix={metrics['mix_gain']:+.3f}, sym={metrics['sym_gain']:+.3f}) "
                f"wp={metrics['model_wp']:.4f} (base={metrics['base_wp']:.4f}, gain={metrics['wp_gain']:+.4f}) "
                f"acts={metrics['counts']} base_acts={metrics['base_counts']}"
            )

    assert best_state is not None and best_metrics is not None
    print(
        f"[train-p2] BEST stage={stage} val_loss={best_metrics['loss']:.4f} "
        f"ev_gain={best_metrics['ev_gain']:+.3f} (mix={best_metrics['mix_gain']:+.3f}, sym={best_metrics['sym_gain']:+.3f}) "
        f"wp_gain={best_metrics['wp_gain']:+.4f} acts={best_metrics['counts']} base_acts={best_metrics['base_counts']}"
    )

    ckpt_path.parent.mkdir(parents=True, exist_ok=True)
    if ckpt_path.is_file():
        bundle = torch.load(str(ckpt_path), map_location="cpu", weights_only=False)
        if not isinstance(bundle, dict):
            bundle = {}
    else:
        bundle = {}
    bundle[stage] = best_state
    # Fill any uninitialized heads with deterministic zero-init placeholders so
    # intermediate v2 exports can always validate cleanly while datagen selectively
    # enables only trained heads via --enable-heads.
    for other in PHASE_NAMES:
        if other not in bundle:
            oi, oo = PHASE_SPECS[other]
            placeholder = PhaseDecisionNet(oi, oo, PHASE_HIDDEN_DIM)
            with torch.no_grad():
                for p in placeholder.parameters():
                    p.zero_()
            bundle[other] = {k: v.detach().cpu().clone() for k, v in placeholder.state_dict().items()}
    torch.save(bundle, str(ckpt_path))
    print(f"[train-p2] saved stage={stage} into {ckpt_path}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", type=str, required=True, choices=PHASE_NAMES)
    ap.add_argument("--data", type=str, nargs="+", required=True)
    ap.add_argument("--weights", type=float, nargs="*", default=None)
    ap.add_argument("--ckpt", type=str, required=True)
    ap.add_argument("--epochs", type=int, default=35)
    ap.add_argument("--batch-size", type=int, default=256)
    ap.add_argument("--lr", type=float, default=5e-4)
    ap.add_argument("--weight-decay", type=float, default=5e-3)
    ap.add_argument("--dropout", type=float, default=0.25)
    ap.add_argument("--seed", type=int, default=2026)
    args = ap.parse_args()

    paths = [pathlib.Path(p) for p in args.data]
    weights = args.weights if args.weights else [1.0] * len(paths)
    if len(weights) != len(paths):
        raise ValueError("--weights length must match --data length")
    train_stage(
        stage=args.stage,
        data_paths=paths,
        data_weights=weights,
        ckpt_path=pathlib.Path(args.ckpt),
        epochs=args.epochs,
        batch_size=args.batch_size,
        lr=args.lr,
        weight_decay=args.weight_decay,
        dropout=args.dropout,
        seed=args.seed,
    )


if __name__ == "__main__":
    main()
