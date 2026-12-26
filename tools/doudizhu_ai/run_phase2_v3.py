"""Orchestrate V3 Phase 2 (BID / ROB / REVEAL / DOUBLE) backward-induction
counterfactual data generation, training (`train_phase2_v3.py`), and `DDZNN01`
v4 INT8 export (`export_weights_v3.py`).
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from paths import (
    TOOLS_DIR,
    default_checkpoints_dir,
    default_model_bin,
    default_phase2_dir,
    find_executable,
)

TRAIN_SCRIPT = TOOLS_DIR / "train_phase2_v3.py"
EXPORT_SCRIPT = TOOLS_DIR / "export_weights_v3.py"


def run_cmd(cmd) -> None:
    print("\n>>>", " ".join(str(x) for x in cmd), flush=True)
    t0 = time.time()
    result = subprocess.run([str(x) for x in cmd], check=True)
    print(f"<<< done in {time.time() - t0:.1f}s (rc={result.returncode})", flush=True)


def run_phase2_v3(args) -> pathlib.Path:
    work_dir = pathlib.Path(args.phase2_dir) if args.phase2_dir else default_phase2_dir(args.workdir)
    work_dir.mkdir(parents=True, exist_ok=True)
    play_ckpt = pathlib.Path(args.play_ckpt) if args.play_ckpt else (default_checkpoints_dir(args.workdir) / "ddz_v3_rl.pt")
    datagen = pathlib.Path(args.datagen) if args.datagen else find_executable("doudizhu_phase2_datagen")

    v3_play_bin = work_dir / "v3_play.bin"
    if not (args.reuse_v3_bin and v3_play_bin.is_file()):
        run_cmd([
            sys.executable, EXPORT_SCRIPT,
            "--ckpt", play_ckpt,
            "--out", v3_play_bin,
            "--no-fixture",
        ])

    ckpt_p2 = pathlib.Path(args.ckpt) if args.ckpt else (work_dir / "phase2_v3.pt")
    if ckpt_p2.exists() and not args.keep_ckpt:
        ckpt_p2.unlink()

    train_common = [
        "--ckpt", ckpt_p2,
        "--epochs", str(args.epochs),
        "--lr", str(args.lr),
        "--weight-decay", str(args.weight_decay),
        "--dropout", str(args.dropout),
    ]

    stages = [
        ("double", args.deals_double, 3000001, v3_play_bin, "none", 0.0, 0.25, 40261, "v4_d.bin"),
        ("reveal", args.deals_reveal, 3000002, work_dir / "v4_d.bin", "double", 0.0, 0.0, 40262, "v4_dr.bin"),
        ("rob", args.deals_rob, 3000003, work_dir / "v4_dr.bin", "double,reveal", 0.15, 0.0, 40263, "v4_drr.bin"),
        ("bid", args.deals_bid, 3000004, work_dir / "v4_drr.bin", "double,reveal,rob", 0.15, 0.0, 40264, "v4_full.bin"),
    ]

    out_bin = work_dir / "v4_full.bin"
    for stage, deals, seed, model_bin, enable_heads, explore, force_rev, tseed, export_name in stages:
        data_file = work_dir / f"v3_{stage}.bin"
        if not (args.reuse_data and data_file.is_file()):
            dg_cmd = [
                datagen,
                "--stage", stage,
                "--deals", str(deals),
                "--threads", str(args.threads),
                "--seed", str(seed),
                "--model", model_bin,
                "--out", data_file,
                "--enable-heads", enable_heads,
                "--mix-adv-ratio", str(args.mix_adv_ratio),
                "--adv-worlds", str(args.adv_worlds),
            ]
            if explore > 0.0:
                dg_cmd += ["--explore-prob", str(explore)]
            if force_rev > 0.0:
                dg_cmd += ["--force-reveal-prob", str(force_rev)]
            run_cmd(dg_cmd)

        run_cmd([
            sys.executable, TRAIN_SCRIPT,
            "--stage", stage,
            "--data", data_file,
            "--seed", str(tseed),
            *train_common,
        ])

        out_bin = work_dir / export_name
        run_cmd([
            sys.executable, EXPORT_SCRIPT,
            "--ckpt", play_ckpt,
            "--phase2-ckpt", ckpt_p2,
            "--out", out_bin,
            "--no-fixture",
        ])

    if args.install_repo_model:
        run_cmd([
            sys.executable, EXPORT_SCRIPT,
            "--ckpt", play_ckpt,
            "--phase2-ckpt", ckpt_p2,
            "--phase2-data-dir", work_dir,
            "--out", default_model_bin(),
        ])
    print("\n=== V3 PHASE 2 COMPLETE ===", out_bin, flush=True)
    return out_bin


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Run V3 Phase 2 counterfactual training pipeline.")
    ap.add_argument("--workdir", type=str, default=None)
    ap.add_argument("--phase2-dir", type=str, default=None)
    ap.add_argument("--datagen", type=str, default=None)
    ap.add_argument("--play-ckpt", type=str, default=None)
    ap.add_argument("--ckpt", type=str, default=None)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--deals-double", type=int, default=16000)
    ap.add_argument("--deals-reveal", type=int, default=14000)
    ap.add_argument("--deals-rob", type=int, default=16000)
    ap.add_argument("--deals-bid", type=int, default=16000)
    ap.add_argument("--mix-adv-ratio", type=float, default=0.35)
    ap.add_argument("--adv-worlds", type=int, default=4)
    ap.add_argument("--epochs", type=int, default=40)
    ap.add_argument("--lr", type=float, default=5e-4)
    ap.add_argument("--weight-decay", type=float, default=5e-3)
    ap.add_argument("--dropout", type=float, default=0.25)
    ap.add_argument("--reuse-data", action="store_true")
    ap.add_argument("--reuse-v3-bin", action="store_true")
    ap.add_argument("--keep-ckpt", action="store_true")
    ap.add_argument("--install-repo-model", action="store_true")
    run_phase2_v3(ap.parse_args())
