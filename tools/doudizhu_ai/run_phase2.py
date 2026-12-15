"""Orchestrate Phase 2 (BID / ROB / REVEAL / DOUBLE) counterfactual data generation,
training, and INT8 export in backward-induction order (double -> reveal -> rob -> bid).

Round 1 (default, shipping pipeline) trains regularized residual MLP heads from a v1
play model with downstream learned heads enabled one stage at a time.
Round 2 (optional, experimental) runs an Iterated Best Response pass initialized from
Round 1 weights and datasets.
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

TRAIN_SCRIPT = TOOLS_DIR / "train_phase2.py"
EXPORT_SCRIPT = TOOLS_DIR / "export_weights.py"


def run_cmd(cmd) -> None:
    print("\n>>>", " ".join(str(x) for x in cmd), flush=True)
    t0 = time.time()
    result = subprocess.run([str(x) for x in cmd], check=True)
    print(f"<<< done in {time.time() - t0:.1f}s (rc={result.returncode})", flush=True)


def run_round1(args, datagen: pathlib.Path, work_dir: pathlib.Path, play_ckpt: pathlib.Path) -> pathlib.Path:
    v1_bin = pathlib.Path(args.v1_bin) if args.v1_bin else (work_dir / "v1_phase1.bin")
    if not v1_bin.is_file():
        run_cmd([
            sys.executable, EXPORT_SCRIPT,
            "--ckpt", play_ckpt,
            "--out", v1_bin,
            "--no-fixture",
        ])

    ckpt_r1 = pathlib.Path(args.ckpt) if args.ckpt else (work_dir / "phase2_r1_reg.pt")
    if ckpt_r1.exists() and not args.keep_ckpt:
        ckpt_r1.unlink()

    train_common = [
        "--ckpt", ckpt_r1,
        "--epochs", str(args.epochs),
        "--lr", str(args.lr),
        "--weight-decay", str(args.weight_decay),
        "--dropout", str(args.dropout),
    ]

    stages = [
        ("double", args.deals_double, 1000001, v1_bin, "none", 0.0, 0.25, 20261, "v2_r1_d.bin"),
        ("reveal", args.deals_reveal, 1000002, work_dir / "v2_r1_d.bin", "double", 0.0, 0.0, 20262, "v2_r1_dr.bin"),
        ("rob", args.deals_rob, 1000003, work_dir / "v2_r1_dr.bin", "double,reveal", 0.15, 0.0, 20263, "v2_r1_drr.bin"),
        ("bid", args.deals_bid, 1000004, work_dir / "v2_r1_drr.bin", "double,reveal,rob", 0.15, 0.0, 20264, "v2_r1_reg.bin"),
    ]

    out_bin = work_dir / "v2_r1_reg.bin"
    for stage, deals, seed, model_bin, enable_heads, explore, force_rev, tseed, export_name in stages:
        data_file = work_dir / f"r1_{stage}.bin"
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
            "--phase2-ckpt", ckpt_r1,
            "--out", out_bin,
            "--no-fixture",
        ])

    if args.install_repo_model:
        run_cmd([
            sys.executable, EXPORT_SCRIPT,
            "--ckpt", play_ckpt,
            "--phase2-ckpt", ckpt_r1,
            "--phase2-data-dir", work_dir,
            "--out", default_model_bin(),
        ])
    print("\n=== PHASE 2 ROUND 1 COMPLETE ===", out_bin, flush=True)
    return out_bin


def run_round2(args, datagen: pathlib.Path, work_dir: pathlib.Path, play_ckpt: pathlib.Path) -> pathlib.Path:
    bin_r1 = pathlib.Path(args.init_v2_bin) if args.init_v2_bin else (work_dir / "v2_r1_reg.bin")
    if not bin_r1.is_file():
        raise FileNotFoundError(f"Round 2 requires an existing Round 1 v2 model: {bin_r1}")

    ckpt_r2 = pathlib.Path(args.ckpt) if args.ckpt else (work_dir / "phase2_r2.pt")
    if ckpt_r2.exists() and not args.keep_ckpt:
        ckpt_r2.unlink()

    train_common = [
        "--ckpt", ckpt_r2,
        "--epochs", str(args.epochs),
        "--lr", str(args.lr),
        "--weight-decay", str(args.weight_decay),
        "--dropout", str(args.dropout),
    ]

    stages = [
        ("double", args.deals_double, 2000001, 0.05, 0.20, 0.25, 30261),
        ("reveal", args.deals_reveal, 2000002, 0.05, 0.0, 0.30, 30262),
        ("rob", args.deals_rob, 2000003, 0.08, 0.0, 0.30, 30263),
        ("bid", args.deals_bid, 2000004, 0.08, 0.0, 0.30, 30264),
    ]

    for stage, deals, seed, explore, force_rev, r1_weight, tseed in stages:
        r1_file = work_dir / f"r1_{stage}.bin"
        r2_file = work_dir / f"r2_{stage}.bin"
        if not (args.reuse_data and r2_file.is_file()):
            dg_cmd = [
                datagen,
                "--stage", stage,
                "--deals", str(deals),
                "--threads", str(args.threads),
                "--seed", str(seed),
                "--model", bin_r1,
                "--out", r2_file,
                "--enable-heads", "all",
                "--mix-adv-ratio", str(args.mix_adv_ratio),
                "--adv-worlds", str(args.adv_worlds),
                "--explore-prob", str(explore),
            ]
            if force_rev > 0.0:
                dg_cmd += ["--force-reveal-prob", str(force_rev)]
            run_cmd(dg_cmd)

        data_args = [r1_file, r2_file] if r1_file.is_file() else [r2_file]
        weight_args = [str(r1_weight), "1.0"] if r1_file.is_file() else ["1.0"]
        run_cmd([
            sys.executable, TRAIN_SCRIPT,
            "--stage", stage,
            "--data", *data_args,
            "--weights", *weight_args,
            "--seed", str(tseed),
            *train_common,
        ])

    out_bin = work_dir / "v2_r2.bin"
    run_cmd([
        sys.executable, EXPORT_SCRIPT,
        "--ckpt", play_ckpt,
        "--phase2-ckpt", ckpt_r2,
        "--out", out_bin,
        "--no-fixture",
    ])
    print("\n=== PHASE 2 ROUND 2 (EXPERIMENTAL) COMPLETE ===", out_bin, flush=True)
    return out_bin


def main() -> None:
    ap = argparse.ArgumentParser(description="Run Phase 2 counterfactual training pipeline.")
    ap.add_argument("--round", type=int, choices=(1, 2), default=1)
    ap.add_argument("--workdir", type=str, default=None, help="Training workdir (or DDZ_AI_WORKDIR env)")
    ap.add_argument("--phase2-dir", type=str, default=None, help="Directory for Phase 2 datasets and checkpoints")
    ap.add_argument("--datagen", type=str, default=None, help="Path to doudizhu_phase2_datagen executable")
    ap.add_argument("--play-ckpt", type=str, default=None, help="Phase 1 play checkpoint")
    ap.add_argument("--v1-bin", type=str, default=None, help="Round 1 starting v1 model binary (auto-exported if omitted)")
    ap.add_argument("--init-v2-bin", type=str, default=None, help="Round 2 starting v2 model binary")
    ap.add_argument("--ckpt", type=str, default=None, help="Output Phase 2 PyTorch checkpoint bundle path")
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--deals-double", type=int, default=24000)
    ap.add_argument("--deals-reveal", type=int, default=20000)
    ap.add_argument("--deals-rob", type=int, default=24000)
    ap.add_argument("--deals-bid", type=int, default=24000)
    ap.add_argument("--mix-adv-ratio", type=float, default=0.50)
    ap.add_argument("--adv-worlds", type=int, default=6)
    ap.add_argument("--epochs", type=int, default=35)
    ap.add_argument("--lr", type=float, default=5e-4)
    ap.add_argument("--weight-decay", type=float, default=5e-3)
    ap.add_argument("--dropout", type=float, default=0.25)
    ap.add_argument("--reuse-data", action="store_true", help="Reuse existing r1_*.bin/r2_*.bin datasets")
    ap.add_argument("--keep-ckpt", action="store_true", help="Do not delete existing output checkpoint before training")
    ap.add_argument("--install-repo-model", action="store_true", help="Also export to data/doudizhu_ai.bin and refresh test fixtures")
    args = ap.parse_args()

    work_dir = pathlib.Path(args.phase2_dir) if args.phase2_dir else default_phase2_dir(args.workdir)
    work_dir.mkdir(parents=True, exist_ok=True)
    play_ckpt = pathlib.Path(args.play_ckpt) if args.play_ckpt else (default_checkpoints_dir(args.workdir) / "student_distill.pt")
    datagen = pathlib.Path(args.datagen) if args.datagen else find_executable("doudizhu_phase2_datagen")

    if args.round == 1:
        run_round1(args, datagen, work_dir, play_ckpt)
    else:
        run_round2(args, datagen, work_dir, play_ckpt)


if __name__ == "__main__":
    main()
