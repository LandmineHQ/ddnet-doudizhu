"""Export DDZCardNet (+ optional Phase 2 bidding/robbing/reveal/doubling heads)
INT8 weights to ddnet_doudizhu/data/doudizhu_ai.bin plus PyTorch reference
fixtures for C++ unit tests.

Binary format v1/v2 ("DDZNN01\\0"):
  Header (20 bytes):
    magic[8] = "DDZNN01\0"
    uint32 version = 1 (play only) or 2 (play + 4 phase heads)
    uint32 header_size = 20
    uint32 crc32 (over entire payload after header)
  Payload (common v1/v2 prefix):
    uint32 num_roles = 3
    For each of 3 roles (landlord, landlord_down, landlord_up):
      uint32 state_dim (379 or 490)
      uint32 blob_len
      uint8 blob[blob_len]
  Payload (v2 suffix, present iff version == 2):
    uint32 num_phases = 4  (bid, rob, reveal, double)
    For each phase head:
      uint32 in_dim (120, 128, 176, 292)
      uint32 out_dim (8, 4, 4, 4)
      uint32 blob_len
      uint8 blob[blob_len]  // 4 linear layers: fc1, b1_fc1, b1_fc2, fc_out
"""

from __future__ import annotations

import argparse
import json
import pathlib
import struct
import sys
import zlib
from typing import Optional

import numpy as np
import torch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from model import DDZCardNet, PHASE_HIDDEN_DIM, PHASE_NAMES, PHASE_SPECS, PhaseDecisionNet
from paths import default_checkpoints_dir, default_model_bin, default_ref_fixture
from sim_env import SimPool, state_x

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]

LINEAR_ORDER = [
    ("s_in", 128 + 379, 384),  # placeholder in_dim replaced per role
    ("s_b1_fc1", 384, 384),
    ("s_b1_fc2", 384, 384),
    ("s_b2_fc1", 384, 384),
    ("s_b2_fc2", 384, 384),
    ("s_proj", 384, 192),
    ("a_fc1", 124, 192),
    ("a_fc2", 192, 192),
    ("a_fc3", 192, 192),
    ("a_out", 192, 2),
]

PHASE_LINEAR_ORDER = ["fc1", "b1_fc1", "b1_fc2", "fc_out"]


def quantize_row(weight_f32: np.ndarray):
    rows, cols = weight_f32.shape
    max_abs = np.max(np.abs(weight_f32), axis=1)
    scale = np.maximum(max_abs / 127.0, 1e-8).astype(np.float32)
    q = np.clip(np.round(weight_f32 / scale[:, None]), -127, 127).astype(np.int8)
    return q, scale


def pack_layer(out_dim: int, in_dim: int, weight: np.ndarray, bias: np.ndarray):
    q, scale = quantize_row(weight.astype(np.float32))
    out = bytearray()
    out += struct.pack("<ii", out_dim, in_dim)
    out += scale.astype("<f4").tobytes()
    out += q.astype(np.int8).tobytes()
    out += bias.astype("<f4").tobytes()
    return bytes(out), (q, scale, bias.astype(np.float32))


def pack_role(model: DDZCardNet):
    sd = {k: v.detach().cpu().numpy() for k, v in model.state_dict().items()}
    blob = bytearray()
    blob += struct.pack("<ii", 162, 128)
    for key in ["lstm.weight_ih_l0", "lstm.weight_hh_l0"]:
        w = sd[key].astype(np.float32)
        q, scale = quantize_row(w)
        blob += scale.astype("<f4").tobytes()
        blob += q.astype(np.int8).tobytes()
    blob += sd["lstm.bias_ih_l0"].astype("<f4").tobytes()
    blob += sd["lstm.bias_hh_l0"].astype("<f4").tobytes()

    metadata = {}
    for name, in_dim_default, out_dim in LINEAR_ORDER:
        in_dim = (model.hist_dim + model.state_dim) if name == "s_in" else in_dim_default
        w = sd[f"{name}.weight"].astype(np.float32)
        assert w.shape == (out_dim, in_dim), f"{name}: got {w.shape} expected {(out_dim, in_dim)}"
        bias = sd[f"{name}.bias"].astype(np.float32) if f"{name}.bias" in sd else np.zeros(out_dim, dtype=np.float32)
        packed, info = pack_layer(out_dim, in_dim, w, bias)
        blob += packed
        metadata[name] = info
    return bytes(blob), metadata


def build_role_meta(model: DDZCardNet):
    sd = {k: v.detach().cpu().numpy() for k, v in model.state_dict().items()}
    meta = {}
    meta["lstm_ih_q"], meta["lstm_ih_s"] = quantize_row(sd["lstm.weight_ih_l0"].astype(np.float32))
    meta["lstm_hh_q"], meta["lstm_hh_s"] = quantize_row(sd["lstm.weight_hh_l0"].astype(np.float32))
    meta["lstm_bih"] = sd["lstm.bias_ih_l0"].astype(np.float32)
    meta["lstm_bhh"] = sd["lstm.bias_hh_l0"].astype(np.float32)
    for name, _, _ in LINEAR_ORDER:
        w = sd[f"{name}.weight"].astype(np.float32)
        b = sd[f"{name}.bias"].astype(np.float32) if f"{name}.bias" in sd else np.zeros(w.shape[0], dtype=np.float32)
        q, sc = quantize_row(w)
        meta[name] = (q, sc, b)
    return meta


def quantized_predict(role_meta, z: np.ndarray, x_state: np.ndarray, x_actions: np.ndarray) -> np.ndarray:
    """Vectorized replica of C++ INT8 inference in bot_nn.cpp."""
    h = np.zeros(128, dtype=np.float32)
    c = np.zeros(128, dtype=np.float32)
    wih = role_meta["lstm_ih_q"].astype(np.float32)
    sih = role_meta["lstm_ih_s"]
    whh = role_meta["lstm_hh_q"].astype(np.float32)
    shh = role_meta["lstm_hh_s"]
    bih = role_meta["lstm_bih"]
    bhh = role_meta["lstm_bhh"]
    for t in range(z.shape[0]):
        xi = z[t].astype(np.float32)
        gates = (wih @ xi) * sih + bih + (whh @ h) * shh + bhh
        i = 1.0 / (1.0 + np.exp(-gates[0:128]))
        f = 1.0 / (1.0 + np.exp(-gates[128:256]))
        g = np.tanh(gates[256:384])
        o = 1.0 / (1.0 + np.exp(-gates[384:512]))
        c = f * c + i * g
        h = o * np.tanh(c)

    def lin(name, x):
        q, sc, b = role_meta[name]
        return (q.astype(np.float32) @ x) * sc + b

    s = np.maximum(0.0, lin("s_in", np.concatenate([h, x_state.astype(np.float32)])))
    s = np.maximum(0.0, s + lin("s_b1_fc2", np.maximum(0.0, lin("s_b1_fc1", s))))
    s = np.maximum(0.0, s + lin("s_b2_fc2", np.maximum(0.0, lin("s_b2_fc1", s))))
    s_proj = lin("s_proj", s)

    xa = x_actions.astype(np.float32)
    a1 = np.maximum(0.0, s_proj[None, :] + (xa @ role_meta["a_fc1"][0].T.astype(np.float32)) * role_meta["a_fc1"][1][None, :])
    a2 = np.maximum(0.0, (a1 @ role_meta["a_fc2"][0].T.astype(np.float32)) * role_meta["a_fc2"][1][None, :] + role_meta["a_fc2"][2][None, :])
    a3_tmp = (a2 @ role_meta["a_fc3"][0].T.astype(np.float32)) * role_meta["a_fc3"][1][None, :] + role_meta["a_fc3"][2][None, :]
    a3 = np.maximum(0.0, a1 + a3_tmp)
    out = (a3 @ role_meta["a_out"][0].T.astype(np.float32)) * role_meta["a_out"][1][None, :] + role_meta["a_out"][2][None, :]
    return out.astype(np.float32)


def pack_phase(model: PhaseDecisionNet):
    sd = {k: v.detach().cpu().numpy() for k, v in model.state_dict().items()}
    blob = bytearray()
    meta = {}
    for name in PHASE_LINEAR_ORDER:
        w = sd[f"{name}.weight"].astype(np.float32)
        b = sd[f"{name}.bias"].astype(np.float32)
        out_dim, in_dim = w.shape
        packed, info = pack_layer(out_dim, in_dim, w, b)
        blob += packed
        meta[name] = info
    return bytes(blob), meta


def quantized_phase_predict(phase_meta, x: np.ndarray) -> np.ndarray:
    """Exact replica of C++ bot_nn.cpp EvaluatePhaseRaw."""
    def lin(name, v):
        q, sc, b = phase_meta[name]
        return (v @ q.T.astype(np.float32)) * sc[None, :] + b[None, :]

    xf = x.astype(np.float32)
    if xf.ndim == 1:
        xf = xf[None, :]
    h0 = np.maximum(0.0, lin("fc1", xf))
    tmp = np.maximum(0.0, lin("b1_fc1", h0))
    h1 = np.maximum(0.0, h0 + lin("b1_fc2", tmp))
    return lin("fc_out", h1).astype(np.float32)


def export_checkpoint(
    ckpt_path: pathlib.Path,
    out_bin: pathlib.Path,
    fixture_path: Optional[pathlib.Path],
    phase2_ckpt: Optional[pathlib.Path] = None,
    phase2_data_dir: Optional[pathlib.Path] = None,
    num_fixtures: int = 16,
    skip_verify_play: bool = False,
):
    sd = torch.load(str(ckpt_path), map_location="cpu", weights_only=False)
    models = {}
    for r in ROLE_NAMES:
        m = DDZCardNet(r)
        m.load_state_dict(sd[r] if isinstance(sd, dict) and r in sd else sd)
        m.eval()
        models[r] = m

    payload = bytearray()
    payload += struct.pack("<I", 3)
    for r in ROLE_NAMES:
        blob, _ = pack_role(models[r])
        payload += struct.pack("<II", models[r].state_dim, len(blob))
        payload += blob

    version = 1
    phase_models = {}
    phase_metas = {}
    if phase2_ckpt is not None:
        p2_sd = torch.load(str(phase2_ckpt), map_location="cpu", weights_only=False)
        version = 2
        payload += struct.pack("<I", len(PHASE_NAMES))
        for pname in PHASE_NAMES:
            in_dim, out_dim = PHASE_SPECS[pname]
            pm = PhaseDecisionNet(in_dim, out_dim, PHASE_HIDDEN_DIM)
            pm.load_state_dict(p2_sd[pname])
            pm.eval()
            pblob, pmeta = pack_phase(pm)
            payload += struct.pack("<III", in_dim, out_dim, len(pblob))
            payload += pblob
            phase_models[pname] = pm
            phase_metas[pname] = pmeta

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = b"DDZNN01\x00" + struct.pack("<III", version, 20, crc)
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    out_bin.write_bytes(header + bytes(payload))
    print(f"[export] wrote v{version} {out_bin} ({out_bin.stat().st_size / 1024 / 1024:.2f} MB) crc=0x{crc:08x}")

    if fixture_path is None:
        return

    fixtures = []
    if not skip_verify_play:
        metas = {r: build_role_meta(models[r]) for r in ROLE_NAMES}
        pool = SimPool(1)
        max_wp_err = 0.0
        max_adp_err = 0.0
        max_score_err = 0.0
        match = 0
        total = 0
        for deal in range(80):
            rc = pool.reset(0, 0xABCD1234 + deal * 97, 0x5678EF90 + deal * 53, 0)
            if rc != 0:
                continue
            for step in range(12):
                obs = pool.get_obs(0)
                role = obs["role"]
                rname = ROLE_NAMES[role]
                xs = state_x(obs, "ext")
                z = obs["z"]
                xa = obs["actions_ext"]
                with torch.no_grad():
                    q_fp = models[rname].forward(
                        torch.from_numpy(z).unsqueeze(0),
                        torch.from_numpy(xs).unsqueeze(0),
                        torch.from_numpy(xa),
                    ).numpy()
                q_q = quantized_predict(metas[rname], z, xs, xa)
                wp_err = float(np.max(np.abs(q_fp[:, 0] - q_q[:, 0])))
                adp_err = float(np.max(np.abs(q_fp[:, 1] - q_q[:, 1])))
                s_fp = q_fp[:, 0] + 0.08 * np.tanh(q_fp[:, 1] * 0.25)
                s_q = q_q[:, 0] + 0.08 * np.tanh(q_q[:, 1] * 0.25)
                score_err = float(np.max(np.abs(s_fp - s_q)))
                max_wp_err = max(max_wp_err, wp_err)
                max_adp_err = max(max_adp_err, adp_err)
                max_score_err = max(max_score_err, score_err)
                total += 1
                if int(np.argmax(q_fp[:, 0])) == int(np.argmax(q_q[:, 0])):
                    match += 1
                if len(fixtures) < num_fixtures and role in (0, 1, 2):
                    fixtures.append({
                        "role": int(role),
                        "z": z.tolist(),
                        "x_state": xs.tolist(),
                        "actions": xa.tolist(),
                        "fp32": q_fp.tolist(),
                        "quant_py": q_q.tolist(),
                        "expected_argmax": int(np.argmax(q_fp[:, 0])),
                        "quant_argmax": int(np.argmax(q_q[:, 0])),
                    })
                action = int(np.argmax(q_q[:, 0]))
                try:
                    done, _, _, _ = pool.step(0, action)
                except Exception:
                    break
                if done:
                    break
        pool.close()
        print(
            f"[export-verify] play states={total} max_wp_err={max_wp_err:.5f} max_score_err={max_score_err:.5f} "
            f"max_adp_err={max_adp_err:.5f} argmax_match={match}/{total} ({100 * match / max(1, total):.1f}%)"
        )
        assert max_wp_err < 0.04, f"INT8 WP drift too high: {max_wp_err}"
        assert max_score_err < 0.04, f"INT8 combined score drift too high: {max_score_err}"
        assert max_adp_err < 0.50, f"INT8 ADP drift too high: {max_adp_err}"
        assert match / max(1, total) >= 0.95, f"argmax agreement too low: {match}/{total}"

    phase_fixtures = []
    if version == 2:
        rng = np.random.default_rng(20261215)
        for pidx, pname in enumerate(PHASE_NAMES):
            in_dim, out_dim = PHASE_SPECS[pname]
            # Prefer real samples from phase2_data_dir if provided, else synthetic unit-scale vectors.
            samples = None
            if phase2_data_dir is not None:
                cand = sorted(phase2_data_dir.glob(f"*{pname}*.bin"))
                if cand:
                    raw = cand[-1].read_bytes()
                    if len(raw) >= 24 and raw[:8] == b"DDZP2D01":
                        _, fdim, numa, nsamp = struct.unpack("<IIII", raw[8:24])
                        if fdim == in_dim and nsamp >= 64:
                            stride = fdim + numa * 3 + 4
                            arr = np.frombuffer(raw, dtype="<f4", offset=24).reshape(nsamp, stride)
                            take = np.linspace(0, nsamp - 1, min(256, nsamp), dtype=np.int64)
                            samples = arr[take, :in_dim].copy()
            if samples is None:
                samples = rng.uniform(0.0, 1.0, size=(128, in_dim)).astype(np.float32)

            with torch.no_grad():
                y_fp = phase_models[pname](torch.from_numpy(samples)).numpy()
            y_q = quantized_phase_predict(phase_metas[pname], samples)
            ev_err = float(np.max(np.abs(y_fp[:, 0::2] - y_q[:, 0::2])))
            wp_fp = 1.0 / (1.0 + np.exp(-np.clip(y_fp[:, 1::2], -30.0, 30.0)))
            wp_q = 1.0 / (1.0 + np.exp(-np.clip(y_q[:, 1::2], -30.0, 30.0)))
            wp_err = float(np.max(np.abs(wp_fp - wp_q)))
            ev_agree = float(np.mean(np.argmax(y_fp[:, 0::2], axis=1) == np.argmax(y_q[:, 0::2], axis=1)))
            print(
                f"[export-verify] phase={pname} n={len(samples)} max_ev_err={ev_err:.5f} "
                f"max_wp_err={wp_err:.5f} argmax_agree={100.0 * ev_agree:.1f}%"
            )
            assert ev_err < 0.25, f"Phase {pname} INT8 EV drift too high: {ev_err}"
            assert wp_err < 0.04, f"Phase {pname} INT8 WP drift too high: {wp_err}"
            for k in range(min(4, len(samples))):
                phase_fixtures.append({
                    "head": pidx,
                    "name": pname,
                    "features": samples[k].tolist(),
                    "fp32": y_fp[k].tolist(),
                    "quant_py": y_q[k].tolist(),
                })

    fixture_path.parent.mkdir(parents=True, exist_ok=True)
    out_obj = {"version": version, "fixtures": fixtures}
    if phase_fixtures:
        out_obj["phase_fixtures"] = phase_fixtures
    fixture_path.write_text(json.dumps(out_obj, indent=1), encoding="utf-8")
    print(f"[export] wrote {fixture_path} ({len(fixtures)} play + {len(phase_fixtures)} phase fixtures)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Export DDZ-Net (+ optional Phase 2 heads) to INT8 binary.")
    ap.add_argument("--workdir", type=str, default=None, help="Training workdir (or DDZ_AI_WORKDIR env)")
    ap.add_argument("--ckpt", type=str, default=None, help="Phase 1 play checkpoint (default: <workdir>/checkpoints/student_distill.pt)")
    ap.add_argument("--phase2-ckpt", type=str, default=None, help="Optional Phase 2 heads checkpoint for v2 export")
    ap.add_argument("--phase2-data-dir", type=str, default=None, help="Optional directory containing DDZP2D01 *.bin samples for phase fixtures")
    ap.add_argument("--out", type=str, default=str(default_model_bin()))
    ap.add_argument("--fixture", type=str, default=str(default_ref_fixture()))
    ap.add_argument("--no-fixture", action="store_true")
    args = ap.parse_args()
    ckpt_path = pathlib.Path(args.ckpt) if args.ckpt else (default_checkpoints_dir(args.workdir) / "student_distill.pt")
    export_checkpoint(
        ckpt_path,
        pathlib.Path(args.out),
        None if args.no_fixture else pathlib.Path(args.fixture),
        phase2_ckpt=pathlib.Path(args.phase2_ckpt) if args.phase2_ckpt else None,
        phase2_data_dir=pathlib.Path(args.phase2_data_dir) if args.phase2_data_dir else None,
    )
