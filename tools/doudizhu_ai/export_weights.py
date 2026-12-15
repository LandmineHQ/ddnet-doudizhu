"""Export DDZCardNet INT8 weights to ddnet_doudizhu/data/doudizhu_ai.bin plus PyTorch
reference fixtures for C++ unit tests.

Binary format v1 ("DDZNN01\\0"):
  Header (20 bytes):
    magic[8] = "DDZNN01\0"
    uint32 version = 1
    uint32 header_size = 20
    uint32 crc32 (over entire payload after header)
  Payload:
    uint32 num_roles = 3
    For each of 3 roles (landlord, landlord_down, landlord_up):
      uint32 state_dim (379 or 490)
      uint32 blob_len
      uint8 blob[blob_len]
  Inside each role blob (little-endian):
    * LSTM (input_dim=162, hidden_dim=128, gate order i,f,g,o, total 512 rows):
      int32 input_dim=162, int32 hidden_dim=128
      float32 scale_ih[512], int8 qweight_ih[512*162]
      float32 scale_hh[512], int8 qweight_hh[512*128]
      float32 bias_ih[512], float32 bias_hh[512]
    * 10 linear layers in order:
      s_in, s_b1_fc1, s_b1_fc2, s_b2_fc1, s_b2_fc2, s_proj,
      a_fc1, a_fc2, a_fc3, a_out
      each: int32 out_dim, int32 in_dim, float32 scale[out_dim],
            int8 qweight[out_dim*in_dim], float32 bias[out_dim]
"""

from __future__ import annotations

import argparse
import json
import pathlib
import struct
import sys
import zlib

import numpy as np
import torch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from model import DDZCardNet
from sim_env import SimPool, state_x

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]
CKPT_PATH = pathlib.Path(r"D:\test\ddnet_edge_aim\bohrium\ai-train\checkpoints\student_distill.pt")
OUT_BIN = pathlib.Path(r"D:\test\ddnet_edge_aim\ddnet_doudizhu\data\doudizhu_ai.bin")
TEST_FIXTURE = pathlib.Path(r"D:\test\ddnet_edge_aim\ddnet_doudizhu\src\test\fixtures\doudizhu_ai_ref.json")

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


def export_checkpoint(ckpt_path: pathlib.Path, out_bin: pathlib.Path, fixture_path: pathlib.Path, num_fixtures: int = 16):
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
        blob, meta = pack_role(models[r])
        payload += struct.pack("<II", models[r].state_dim, len(blob))
        payload += blob

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = b"DDZNN01\x00" + struct.pack("<III", 1, 20, crc)
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    out_bin.write_bytes(header + bytes(payload))
    print(f"[export] wrote {out_bin} ({out_bin.stat().st_size / 1024 / 1024:.2f} MB) crc=0x{crc:08x}")

    metas = {r: build_role_meta(models[r]) for r in ROLE_NAMES}
    pool = SimPool(1)
    fixtures = []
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
        f"[export-verify] states={total} max_wp_err={max_wp_err:.5f} max_score_err={max_score_err:.5f} "
        f"max_adp_err={max_adp_err:.5f} argmax_match={match}/{total} ({100 * match / max(1, total):.1f}%)"
    )
    fixture_path.parent.mkdir(parents=True, exist_ok=True)
    fixture_path.write_text(json.dumps({"fixtures": fixtures}, indent=1), encoding="utf-8")
    print(f"[export] wrote {fixture_path} ({len(fixtures)} fixtures)")
    assert max_wp_err < 0.04, f"INT8 WP drift too high: {max_wp_err}"
    assert max_score_err < 0.04, f"INT8 combined score drift too high: {max_score_err}"
    assert max_adp_err < 0.50, f"INT8 ADP drift too high: {max_adp_err}"
    assert match / max(1, total) >= 0.95, f"argmax agreement too low: {match}/{total}"


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--ckpt", type=str, default=str(CKPT_PATH))
    ap.add_argument("--out", type=str, default=str(OUT_BIN))
    ap.add_argument("--fixture", type=str, default=str(TEST_FIXTURE))
    args = ap.parse_args()
    export_checkpoint(pathlib.Path(args.ckpt), pathlib.Path(args.out), pathlib.Path(args.fixture))
