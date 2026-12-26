"""Export DDZNetV3 (+ optional PhaseDecisionNetV3 heads) INT8 weights to
`DDZNN01` v3 (play only) or v4 (play + 4 V3 phase heads) binary format, plus
exact Python quantized reference fixtures for C++ parity unit tests.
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
from model import (
    DDZNetV3,
    PHASE_NAMES,
    PHASE_SPECS_V3,
    PhaseDecisionNetV3,
    V3_ACT_BLOCKS,
    V3_ACT_DIM,
    V3_ACTION_DIM,
    V3_BELIEF_DIM,
    V3_CARD_CHANNELS,
    V3_CONV_CH,
    V3_CONV_EMB,
    V3_CTX_DIM,
    V3_HIST_DIM,
    V3_LSTM_HID,
    V3_NUM_RANKS,
    V3_PHASE_HIDDEN_DIM,
    V3_TRUNK_BLOCKS,
    V3_TRUNK_DIM,
)
from paths import default_checkpoints_dir, default_model_bin, default_ref_fixture
from sim_env import SimPoolV3

ROLE_NAMES = ["landlord", "landlord_down", "landlord_up"]
MASK64 = 0xFFFFFFFFFFFFFFFF


def quantize_row(weight_f32: np.ndarray):
    max_abs = np.max(np.abs(weight_f32), axis=1)
    scale = np.maximum(max_abs / 127.0, 1e-8).astype(np.float32)
    q = np.clip(np.round(weight_f32 / scale[:, None]), -127, 127).astype(np.int8)
    return q, scale


def pack_ln(w: np.ndarray, b: np.ndarray):
    w32 = w.astype(np.float32)
    b32 = b.astype(np.float32)
    out = bytearray()
    out += struct.pack("<i", len(w32))
    out += w32.astype("<f4").tobytes()
    out += b32.astype("<f4").tobytes()
    return bytes(out), (w32, b32)


def pack_linear(w: np.ndarray, b: Optional[np.ndarray]):
    w32 = w.astype(np.float32)
    out_dim, in_dim = w32.shape
    b32 = np.zeros(out_dim, dtype=np.float32) if b is None else b.astype(np.float32)
    q, scale = quantize_row(w32)
    out = bytearray()
    out += struct.pack("<ii", out_dim, in_dim)
    out += scale.astype("<f4").tobytes()
    out += q.astype(np.int8).tobytes()
    out += b32.astype("<f4").tobytes()
    return bytes(out), (q, scale, b32)


def pack_conv1d(w: np.ndarray, b: np.ndarray):
    w32 = w.astype(np.float32)
    out_ch, in_ch, k = w32.shape
    b32 = b.astype(np.float32)
    q, scale = quantize_row(w32.reshape(out_ch, in_ch * k))
    out = bytearray()
    out += struct.pack("<iii", out_ch, in_ch, k)
    out += scale.astype("<f4").tobytes()
    out += q.astype(np.int8).tobytes()
    out += b32.astype("<f4").tobytes()
    return bytes(out), (q.reshape(out_ch, in_ch, k), scale, b32)


def pack_lstm(w_ih: np.ndarray, w_hh: np.ndarray, b_ih: np.ndarray, b_hh: np.ndarray):
    hid = b_ih.shape[0] // 4
    in_dim = w_ih.shape[1]
    q_ih, s_ih = quantize_row(w_ih.astype(np.float32))
    q_hh, s_hh = quantize_row(w_hh.astype(np.float32))
    bih = b_ih.astype(np.float32)
    bhh = b_hh.astype(np.float32)
    out = bytearray()
    out += struct.pack("<ii", in_dim, hid)
    out += s_ih.astype("<f4").tobytes()
    out += q_ih.astype(np.int8).tobytes()
    out += s_hh.astype("<f4").tobytes()
    out += q_hh.astype(np.int8).tobytes()
    out += bih.astype("<f4").tobytes()
    out += bhh.astype("<f4").tobytes()
    return bytes(out), (q_ih, s_ih, q_hh, s_hh, bih + bhh)


def pack_role_v3(model: DDZNetV3):
    sd = {k: v.detach().cpu().numpy() for k, v in model.state_dict().items()}
    blob = bytearray()
    meta = {}

    def add_ln(name: str):
        p, info = pack_ln(sd[f"{name}.weight"], sd[f"{name}.bias"])
        blob.extend(p)
        meta[name] = info

    def add_lin(name: str, has_bias: bool = True):
        b = sd[f"{name}.bias"] if has_bias and f"{name}.bias" in sd else None
        p, info = pack_linear(sd[f"{name}.weight"], b)
        blob.extend(p)
        meta[name] = info

    def add_conv(name: str):
        p, info = pack_conv1d(sd[f"{name}.weight"], sd[f"{name}.bias"])
        blob.extend(p)
        meta[name] = info

    def add_conv_blk(prefix: str):
        add_ln(f"{prefix}.ln1")
        add_conv(f"{prefix}.conv1")
        add_ln(f"{prefix}.ln2")
        add_conv(f"{prefix}.conv2")

    def add_mlp_blk(prefix: str):
        add_ln(f"{prefix}.ln")
        add_lin(f"{prefix}.fc1")
        add_lin(f"{prefix}.fc2")

    # Conv1D encoder
    add_conv("conv_in")
    add_conv_blk("conv_b1")
    add_conv_blk("conv_b2")
    add_ln("conv_ln")
    add_lin("conv_proj")
    add_ln("conv_proj_ln")

    # LSTM
    lp, linfo = pack_lstm(
        sd["lstm.weight_ih_l0"], sd["lstm.weight_hh_l0"], sd["lstm.bias_ih_l0"], sd["lstm.bias_hh_l0"]
    )
    blob.extend(lp)
    meta["lstm"] = linfo

    # State trunk
    add_lin("s_in")
    blob.extend(struct.pack("<I", V3_TRUNK_BLOCKS))
    for i in range(V3_TRUNK_BLOCKS):
        add_mlp_blk(f"s_blocks.{i}")
    add_ln("s_ln")

    # Belief head + enrichment
    add_lin("b_fc1")
    add_lin("b_out")
    add_lin("b_back")
    add_ln("s_final_ln")

    # FiLM + Action head
    add_lin("s_bias")
    add_lin("s_scale")
    add_lin("a_in", has_bias=False)
    blob.extend(struct.pack("<I", V3_ACT_BLOCKS))
    for i in range(V3_ACT_BLOCKS):
        add_mlp_blk(f"a_blocks.{i}")
    add_ln("a_ln")
    add_lin("a_out")

    return bytes(blob), meta


def pack_phase_v3(model: PhaseDecisionNetV3):
    sd = {k: v.detach().cpu().numpy() for k, v in model.state_dict().items()}
    blob = bytearray()
    meta = {}

    def add_ln(name: str):
        p, info = pack_ln(sd[f"{name}.weight"], sd[f"{name}.bias"])
        blob.extend(p)
        meta[name] = info

    def add_lin(name: str):
        p, info = pack_linear(sd[f"{name}.weight"], sd[f"{name}.bias"])
        blob.extend(p)
        meta[name] = info

    add_lin("fc1")
    for bname in ("b1", "b2"):
        add_ln(f"{bname}.ln")
        add_lin(f"{bname}.fc1")
        add_lin(f"{bname}.fc2")
    add_ln("ln")
    add_lin("fc_out")
    return bytes(blob), meta


# ---------------------------------------------------------------------------
# Exact NumPy replica of C++ INT8 dequantized forward (used for unit-test parity)
# ---------------------------------------------------------------------------

def _sigmoid(x: np.ndarray) -> np.ndarray:
    return (1.0 / (1.0 + np.exp(-x.astype(np.float32)))).astype(np.float32)


def _silu(x: np.ndarray) -> np.ndarray:
    x32 = x.astype(np.float32)
    return (x32 * _sigmoid(x32)).astype(np.float32)


def _ln_1d(x: np.ndarray, info) -> np.ndarray:
    w, b = info
    mean = np.mean(x, axis=-1, keepdims=True, dtype=np.float32)
    var = np.mean((x - mean) ** 2, axis=-1, keepdims=True, dtype=np.float32)
    return ((x - mean) / np.sqrt(var + np.float32(1e-5)) * w + b).astype(np.float32)


def _lin(x: np.ndarray, info) -> np.ndarray:
    q, sc, b = info
    w = q.astype(np.float32) * sc[:, None]
    if x.ndim == 1:
        return (w @ x.astype(np.float32) + b).astype(np.float32)
    return (x.astype(np.float32) @ w.T + b[None, :]).astype(np.float32)


def _conv1d_k3_p1(x: np.ndarray, info) -> np.ndarray:
    # x: (C_in, 15)
    q, sc, b = info
    w = q.astype(np.float32) * sc[:, None, None]  # (C_out, C_in, 3)
    out_ch, in_ch, _ = w.shape
    length = x.shape[1]
    padded = np.zeros((in_ch, length + 2), dtype=np.float32)
    padded[:, 1 : 1 + length] = x
    out = np.empty((out_ch, length), dtype=np.float32)
    for pos in range(length):
        patch = padded[:, pos : pos + 3]  # (C_in, 3)
        out[:, pos] = np.tensordot(w, patch, axes=([1, 2], [0, 1])) + b
    return out


def quantized_predict_v3(
    meta: dict,
    cards: np.ndarray,
    z: np.ndarray,
    ctx: np.ndarray,
    bmask: np.ndarray,
    bknown: np.ndarray,
    x_actions: np.ndarray,
):
    c = _conv1d_k3_p1(cards.astype(np.float32), meta["conv_in"])
    for blk in ("conv_b1", "conv_b2"):
        h = _ln_1d(c.T, meta[f"{blk}.ln1"]).T
        h = _conv1d_k3_p1(_silu(h), meta[f"{blk}.conv1"])
        h = _ln_1d(h.T, meta[f"{blk}.ln2"]).T
        h = _conv1d_k3_p1(_silu(h), meta[f"{blk}.conv2"])
        c = c + h
    c = _silu(_ln_1d(c.T, meta["conv_ln"]).T)
    c_emb = _silu(_ln_1d(_lin(c.reshape(-1), meta["conv_proj"]), meta["conv_proj_ln"]))

    q_ih, s_ih, q_hh, s_hh, bias = meta["lstm"]
    w_ih = q_ih.astype(np.float32) * s_ih[:, None]
    w_hh = q_hh.astype(np.float32) * s_hh[:, None]
    h = np.zeros(V3_LSTM_HID, dtype=np.float32)
    cell = np.zeros(V3_LSTM_HID, dtype=np.float32)
    for t in range(z.shape[0]):
        gates = w_ih @ z[t].astype(np.float32) + bias
        if t > 0:
            gates = gates + w_hh @ h
        i = _sigmoid(gates[0:V3_LSTM_HID])
        f = _sigmoid(gates[V3_LSTM_HID : 2 * V3_LSTM_HID])
        g = np.tanh(gates[2 * V3_LSTM_HID : 3 * V3_LSTM_HID]).astype(np.float32)
        o = _sigmoid(gates[3 * V3_LSTM_HID : 4 * V3_LSTM_HID])
        cell = f * cell + i * g
        h = o * np.tanh(cell).astype(np.float32)

    s = _lin(np.concatenate([c_emb, h, ctx.astype(np.float32)]), meta["s_in"])
    for bi in range(V3_TRUNK_BLOCKS):
        u = _silu(_lin(_ln_1d(s, meta[f"s_blocks.{bi}.ln"]), meta[f"s_blocks.{bi}.fc1"]))
        s = s + _lin(u, meta[f"s_blocks.{bi}.fc2"])
    s = _ln_1d(s, meta["s_ln"])

    blog = _lin(_silu(_lin(s, meta["b_fc1"])), meta["b_out"])
    bprob = bmask.astype(np.float32) * bknown.astype(np.float32) + (1.0 - bmask.astype(np.float32)) * _sigmoid(blog)

    s_enr = _ln_1d(s + _lin(bprob, meta["b_back"]), meta["s_final_ln"])
    s_bias = _lin(s_enr, meta["s_bias"])
    s_scale = np.float32(1.0) + np.float32(0.5) * np.tanh(_lin(s_enr, meta["s_scale"])).astype(np.float32)

    a = _silu(s_bias[None, :] + _lin(x_actions.astype(np.float32), meta["a_in"]) * s_scale[None, :])
    for bi in range(V3_ACT_BLOCKS):
        u = _silu(_lin(_ln_1d(a, meta[f"a_blocks.{bi}.ln"]), meta[f"a_blocks.{bi}.fc1"]))
        a = a + _lin(u, meta[f"a_blocks.{bi}.fc2"])
    q = _lin(_ln_1d(a, meta["a_ln"]), meta["a_out"])
    return q.astype(np.float32), bprob.astype(np.float32)


def quantized_phase_predict_v3(meta: dict, x: np.ndarray) -> np.ndarray:
    xf = x.astype(np.float32)
    if xf.ndim == 1:
        xf = xf[None, :]
    h = _lin(xf, meta["fc1"])
    for bname in ("b1", "b2"):
        u = _silu(_lin(_ln_1d(h, meta[f"{bname}.ln"]), meta[f"{bname}.fc1"]))
        h = h + _lin(u, meta[f"{bname}.fc2"])
    return _lin(_ln_1d(h, meta["ln"]), meta["fc_out"]).astype(np.float32)


def _symlog_np(x: np.ndarray) -> np.ndarray:
    x32 = x.astype(np.float32)
    return (np.sign(x32) * np.log1p(np.abs(x32))).astype(np.float32)


def _decision_score_np(q: np.ndarray) -> np.ndarray:
    pw = _sigmoid(q[:, 0])
    ev = pw * q[:, 1] + (1.0 - pw) * q[:, 2]
    return (2.0 * pw - 1.0) + 0.32 * _symlog_np(ev)


def export_v3(
    ckpt_path: pathlib.Path,
    out_bin: pathlib.Path,
    fixture_path: Optional[pathlib.Path],
    phase2_ckpt: Optional[pathlib.Path] = None,
    phase2_data_dir: Optional[pathlib.Path] = None,
    num_fixtures: int = 12,
    skip_verify_play: bool = False,
):
    sd = torch.load(str(ckpt_path), map_location="cpu", weights_only=False)
    models = {}
    metas = {}
    payload = bytearray()
    payload.extend(struct.pack("<I", 3))
    for r in ROLE_NAMES:
        m = DDZNetV3(r)
        m.load_state_dict(sd[r])
        m.eval()
        blob, meta = pack_role_v3(m)
        payload.extend(struct.pack("<I", len(blob)))
        payload.extend(blob)
        models[r] = m
        metas[r] = meta

    version = 3
    phase_models = {}
    phase_metas = {}
    if phase2_ckpt is not None:
        p2_sd = torch.load(str(phase2_ckpt), map_location="cpu", weights_only=False)
        version = 4
        payload.extend(struct.pack("<I", len(PHASE_NAMES)))
        for pname in PHASE_NAMES:
            in_dim, out_dim = PHASE_SPECS_V3[pname]
            pm = PhaseDecisionNetV3(in_dim, out_dim, V3_PHASE_HIDDEN_DIM)
            pm.load_state_dict(p2_sd[pname])
            pm.eval()
            pblob, pmeta = pack_phase_v3(pm)
            payload.extend(struct.pack("<IIII", in_dim, out_dim, V3_PHASE_HIDDEN_DIM, len(pblob)))
            payload.extend(pblob)
            phase_models[pname] = pm
            phase_metas[pname] = pmeta

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = b"DDZNN01\x00" + struct.pack("<III", version, 20, crc)
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    out_bin.write_bytes(header + bytes(payload))
    print(f"[export-v3] wrote v{version} {out_bin} ({out_bin.stat().st_size / 1024 / 1024:.2f} MB) crc=0x{crc:08x}", flush=True)

    if fixture_path is None:
        return

    fixtures = []
    if not skip_verify_play:
        pool = SimPoolV3(n_envs=1, num_threads=1)
        idx = np.array([0], dtype=np.int32)
        max_pw_err = max_ev_err = max_sc_err = max_bel_err = 0.0
        match = total = 0
        role_counts = {0: 0, 1: 0, 2: 0}
        for deal in range(60):
            s0 = np.array([(0xABCD1234 + deal * 97) & MASK64], dtype=np.uint64)
            s1 = np.array([(0x5678EF90 + deal * 53) & MASK64], dtype=np.uint64)
            rm = np.array([1 if deal % 4 == 0 else 0], dtype=np.int32)
            bm = np.array([0], dtype=np.int32)
            rc = pool.reset_batch(idx, s0, s1, rm, bm)
            if rc[0] != 0:
                continue
            for _ in range(10):
                obs = pool.get_obs_v3_batch(idx, need_dz=False, need_oracle=False)
                role = int(obs["roles"][0])
                rname = ROLE_NAMES[role]
                cards = obs["cards"][0]
                z = obs["z"][0]
                ctx = obs["ctx"][0]
                bmask = obs["belief_mask"][0]
                bknown = obs["belief_known"][0]
                xa = obs["actions_v3"]
                with torch.no_grad():
                    q_fp_t, _, bp_fp_t = models[rname](
                        torch.from_numpy(cards).unsqueeze(0),
                        torch.from_numpy(z).unsqueeze(0),
                        torch.from_numpy(ctx).unsqueeze(0),
                        torch.from_numpy(bmask).unsqueeze(0),
                        torch.from_numpy(bknown).unsqueeze(0),
                        torch.from_numpy(xa),
                    )
                    q_fp = q_fp_t.numpy()
                    bp_fp = bp_fp_t.squeeze(0).numpy()
                q_q, bp_q = quantized_predict_v3(metas[rname], cards, z, ctx, bmask, bknown, xa)
                pw_fp, pw_q = _sigmoid(q_fp[:, 0]), _sigmoid(q_q[:, 0])
                ev_fp = pw_fp * q_fp[:, 1] + (1.0 - pw_fp) * q_fp[:, 2]
                ev_q = pw_q * q_q[:, 1] + (1.0 - pw_q) * q_q[:, 2]
                sc_fp, sc_q = _decision_score_np(q_fp), _decision_score_np(q_q)
                max_pw_err = max(max_pw_err, float(np.max(np.abs(pw_fp - pw_q))))
                max_ev_err = max(max_ev_err, float(np.max(np.abs(ev_fp - ev_q))))
                max_sc_err = max(max_sc_err, float(np.max(np.abs(sc_fp - sc_q))))
                max_bel_err = max(max_bel_err, float(np.max(np.abs(bp_fp - bp_q))))
                total += 1
                if int(np.argmax(sc_fp)) == int(np.argmax(sc_q)):
                    match += 1
                if len(fixtures) < num_fixtures and role_counts[role] < (num_fixtures + 2) // 3:
                    role_counts[role] += 1
                    fixtures.append({
                        "role": role,
                        "cards": cards.reshape(-1).tolist(),
                        "z": z.tolist(),
                        "ctx": ctx.tolist(),
                        "belief_mask": bmask.tolist(),
                        "belief_known": bknown.tolist(),
                        "actions": xa.tolist(),
                        "fp32": q_fp.tolist(),
                        "quant_py": q_q.tolist(),
                        "belief_quant_py": bp_q.tolist(),
                        "expected_argmax": int(np.argmax(sc_fp)),
                        "quant_argmax": int(np.argmax(sc_q)),
                    })
                act = np.array([int(np.argmax(sc_q))], dtype=np.int32)
                done, _, _, _, _, _ = pool.step_batch(idx, act, auto_double=False)
                if done[0]:
                    break
        pool.close()
        print(
            f"[export-v3-verify] play states={total} max_pw_err={max_pw_err:.5f} max_sc_err={max_sc_err:.5f} "
            f"max_ev_err={max_ev_err:.5f} max_bel_err={max_bel_err:.5f} "
            f"argmax_match={match}/{total} ({100.0 * match / max(1, total):.1f}%)",
            flush=True,
        )
        assert max_pw_err < 0.04, f"INT8 pw drift too high: {max_pw_err}"
        assert max_sc_err < 0.08, f"INT8 score drift too high: {max_sc_err}"
        assert match / max(1, total) >= 0.94, f"argmax agreement too low: {match}/{total}"

    phase_fixtures = []
    if version == 4:
        rng = np.random.default_rng(20261215)
        for pidx, pname in enumerate(PHASE_NAMES):
            in_dim, out_dim = PHASE_SPECS_V3[pname]
            samples = None
            if phase2_data_dir is not None:
                cand = sorted(phase2_data_dir.glob(f"*{pname}*.bin"))
                if cand:
                    raw = cand[-1].read_bytes()
                    if len(raw) >= 24 and raw[:8] in (b"DDZP2D01", b"DDZP2D02"):
                        _, fdim, numa, nsamp = struct.unpack("<IIII", raw[8:24])
                        stride = fdim + numa * (5 if raw[:8] == b"DDZP2D02" else 3) + 4
                        if fdim == in_dim and nsamp >= 64 and len(raw) == 24 + nsamp * stride * 4:
                            arr = np.frombuffer(raw, dtype="<f4", offset=24).reshape(nsamp, stride)
                            take = np.linspace(0, nsamp - 1, min(256, nsamp), dtype=np.int64)
                            samples = arr[take, :in_dim].copy()
            if samples is None:
                samples = rng.uniform(0.0, 1.0, size=(128, in_dim)).astype(np.float32)

            with torch.no_grad():
                y_fp = phase_models[pname](torch.from_numpy(samples)).numpy()
            y_q = quantized_phase_predict_v3(phase_metas[pname], samples)
            pw_fp = _sigmoid(y_fp[:, 0::3])
            pw_q = _sigmoid(y_q[:, 0::3])
            ev_fp = pw_fp * y_fp[:, 1::3] + (1.0 - pw_fp) * y_fp[:, 2::3]
            ev_q = pw_q * y_q[:, 1::3] + (1.0 - pw_q) * y_q[:, 2::3]
            pw_err = float(np.max(np.abs(pw_fp - pw_q)))
            ev_err = float(np.max(np.abs(ev_fp - ev_q)))
            agree = float(np.mean(np.argmax(ev_fp, axis=1) == np.argmax(ev_q, axis=1)))
            print(
                f"[export-v3-verify] phase={pname} n={len(samples)} max_ev_err={ev_err:.5f} "
                f"max_pw_err={pw_err:.5f} argmax_agree={100.0 * agree:.1f}%",
                flush=True,
            )
            assert pw_err < 0.04, f"Phase {pname} INT8 pw drift too high: {pw_err}"
            assert ev_err < 0.65, f"Phase {pname} INT8 ev drift too high: {ev_err}"
            assert agree >= 0.97, f"Phase {pname} INT8 argmax agreement too low: {agree}"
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
    print(f"[export-v3] wrote {fixture_path} ({len(fixtures)} play + {len(phase_fixtures)} phase fixtures)", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Export DDZNetV3 (+ optional PhaseDecisionNetV3) to DDZNN01 v3/v4.")
    ap.add_argument("--workdir", type=str, default=None)
    ap.add_argument("--ckpt", type=str, default=None)
    ap.add_argument("--phase2-ckpt", type=str, default=None)
    ap.add_argument("--phase2-data-dir", type=str, default=None)
    ap.add_argument("--out", type=str, default=str(default_model_bin()))
    ap.add_argument("--fixture", type=str, default=str(default_ref_fixture()))
    ap.add_argument("--no-fixture", action="store_true")
    ap.add_argument("--skip-verify-play", action="store_true")
    args = ap.parse_args()
    ckpt_path = pathlib.Path(args.ckpt) if args.ckpt else (default_checkpoints_dir(args.workdir) / "ddz_v3_rl.pt")
    export_v3(
        ckpt_path,
        pathlib.Path(args.out),
        None if args.no_fixture else pathlib.Path(args.fixture),
        phase2_ckpt=pathlib.Path(args.phase2_ckpt) if args.phase2_ckpt else None,
        phase2_data_dir=pathlib.Path(args.phase2_data_dir) if args.phase2_data_dir else None,
        skip_verify_play=args.skip_verify_play,
    )
