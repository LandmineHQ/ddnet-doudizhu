"""ctypes wrapper around the native C++ ``doudizhu_sim`` shared library.

The bridge drives the exact server-side rules, session state machine and bots
(`CTableSession`, `rules.cpp`, `bot.cpp`) and returns contiguous float32 tensors
for the DouZero-compatible state/action features plus the extended DDZ-Net
public context and training-only oracle vector.
"""

from __future__ import annotations

import ctypes
import os
import pathlib
from typing import Dict, Optional

import numpy as np

DZ_STATE_DIM = 484
EXT_STATE_DIM = 60
ACTION_DZ_DIM = 54
ACTION_EXT_DIM = 124
ORACLE_DIM = 168
MAX_ACTIONS = 256

V3_CARD_CHANNELS = 36
V3_NUM_RANKS = 15
V3_CARD_MATRIX_DIM = V3_CARD_CHANNELS * V3_NUM_RANKS  # 540
V3_HIST_DIM = 5 * 162  # 810
V3_CTX_DIM = 160
V3_BELIEF_DIM = 108
V3_ACTION_DIM = 156
V3_ORACLE_DIM = 180


def default_library_path() -> pathlib.Path:
    root = pathlib.Path(__file__).resolve().parents[2]  # ddnet_doudizhu/
    candidates = [
        root / "build-release" / "libdoudizhu_sim.dll",
        root / "build-release" / "doudizhu_sim.dll",
        root / "build-release" / "Release" / "doudizhu_sim.dll",
        root / "build-release" / "libdoudizhu_sim.so",
        root / "build-release" / "libdoudizhu_sim.dylib",
        root / "build" / "Release" / "doudizhu_sim.dll",
        root / "build" / "libdoudizhu_sim.dll",
        root / "build" / "doudizhu_sim.dll",
        root / "build" / "libdoudizhu_sim.so",
        root / "build" / "libdoudizhu_sim.dylib",
    ]
    for path in candidates:
        if path.is_file():
            return path
    raise FileNotFoundError("doudizhu_sim shared library not built; looked in: " + ", ".join(map(str, candidates)))


class SimPool:
    """Pool of independent CTableSession environments."""

    def __init__(self, n_envs: int = 1, lib_path: Optional[pathlib.Path] = None):
        self.n_envs = max(1, int(n_envs))
        path = pathlib.Path(lib_path) if lib_path else default_library_path()
        if hasattr(os, "add_dll_directory"):
            os.add_dll_directory(str(path.parent))
        self.lib = ctypes.CDLL(str(path))
        c = self.lib
        c.sim_create.argtypes = [ctypes.c_int]
        c.sim_create.restype = ctypes.c_void_p
        c.sim_destroy.argtypes = [ctypes.c_void_p]
        c.sim_destroy.restype = None
        c.sim_reset.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_int]
        c.sim_reset.restype = ctypes.c_int
        c.sim_get_obs.argtypes = [
            ctypes.c_void_p, ctypes.c_int,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
            ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
        ]
        c.sim_get_obs.restype = ctypes.c_int
        c.sim_step.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        ]
        c.sim_step.restype = ctypes.c_int
        c.sim_bot_action.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_uint64]
        c.sim_bot_action.restype = ctypes.c_int
        c.sim_is_done.argtypes = [ctypes.c_void_p, ctypes.c_int]
        c.sim_is_done.restype = ctypes.c_int
        c.sim_get_hands.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_int]
        c.sim_get_hands.restype = ctypes.c_int
        c.sim_get_raw_state.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_int]
        c.sim_get_raw_state.restype = ctypes.c_int
        self.handle = c.sim_create(self.n_envs)
        if not self.handle:
            raise RuntimeError("sim_create failed")
        self._z_buf = np.empty(5 * 162, dtype=np.float32)
        self._x_dz_buf = np.empty(DZ_STATE_DIM, dtype=np.float32)
        self._x_ext_buf = np.empty(EXT_STATE_DIM, dtype=np.float32)
        self._actions_dz_buf = np.empty(MAX_ACTIONS * ACTION_DZ_DIM, dtype=np.float32)
        self._actions_ext_buf = np.empty(MAX_ACTIONS * ACTION_EXT_DIM, dtype=np.float32)
        self._oracle_buf = np.empty(ORACLE_DIM, dtype=np.float32)

    def close(self) -> None:
        if self.handle:
            self.lib.sim_destroy(self.handle)
            self.handle = None

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def reset(self, env_idx: int, seed0: int, seed1: int, reveal_mode: int = 0) -> int:
        return int(self.lib.sim_reset(self.handle, env_idx, ctypes.c_uint64(seed0), ctypes.c_uint64(seed1), reveal_mode))

    def get_obs(self, env_idx: int) -> Dict[str, np.ndarray]:
        c = self.lib
        seat = ctypes.c_int(0)
        role = ctypes.c_int(0)
        landlord = ctypes.c_int(0)
        z = self._z_buf
        x_dz = self._x_dz_buf
        x_ext = self._x_ext_buf
        num_actions = ctypes.c_int(0)
        actions_dz = self._actions_dz_buf
        actions_ext = self._actions_ext_buf
        oracle = self._oracle_buf
        rc = c.sim_get_obs(
            self.handle, env_idx,
            ctypes.byref(seat), ctypes.byref(role), ctypes.byref(landlord),
            z.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            x_dz.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            x_ext.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            ctypes.byref(num_actions),
            actions_dz.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            actions_ext.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            oracle.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
        )
        n = int(num_actions.value)
        if n <= 0 or n > MAX_ACTIONS:
            raise RuntimeError(f"sim_get_obs failed or invalid action count: rc={rc} n={n} env={env_idx}")
        return {
            "seat": int(seat.value),
            "role": int(role.value),
            "landlord_seat": int(landlord.value),
            "z": z.reshape(5, 162).copy(),
            "x_dz": x_dz.copy(),
            "x_ext": x_ext.copy(),
            "actions_dz": actions_dz[: n * ACTION_DZ_DIM].reshape(n, ACTION_DZ_DIM).copy(),
            "actions_ext": actions_ext[: n * ACTION_EXT_DIM].reshape(n, ACTION_EXT_DIM).copy(),
            "oracle": oracle.copy(),
        }

    def step(self, env_idx: int, action_idx: int):
        done = ctypes.c_int(0)
        won = ctypes.c_int(0)
        delta = ctypes.c_int(0)
        bombs = ctypes.c_int(0)
        rc = self.lib.sim_step(
            self.handle, env_idx, action_idx,
            ctypes.byref(done), ctypes.byref(won), ctypes.byref(delta), ctypes.byref(bombs),
        )
        if rc != 0:
            raise RuntimeError(f"sim_step failed rc={rc} env={env_idx} action={action_idx}")
        return bool(done.value), bool(won.value), int(delta.value), int(bombs.value)

    def bot_action(self, env_idx: int, bot_level: int, seed: int) -> int:
        rc = int(self.lib.sim_bot_action(self.handle, env_idx, bot_level, ctypes.c_uint64(seed & 0xFFFFFFFFFFFFFFFF)))
        if rc < 0:
            raise RuntimeError(f"sim_bot_action failed rc={rc} env={env_idx} level={bot_level}")
        return rc

    def is_done(self, env_idx: int) -> bool:
        return bool(self.lib.sim_is_done(self.handle, env_idx))

    def get_raw_state(self, env_idx: int) -> dict:
        buf = np.zeros(20000, dtype=np.int32)
        rc = self.lib.sim_get_raw_state(
            self.handle, env_idx, buf.ctypes.data_as(ctypes.POINTER(ctypes.c_int)), len(buf)
        )
        if rc != 0:
            raise RuntimeError(f"sim_get_raw_state failed rc={rc}")
        n_rec = int(buf[0])
        def card_id(c: int) -> int:
            return c  # rank*5 + suit
        hands = []
        for seat in range(3):
            n = int(buf[10 + seat])
            cards = [card_id(int(buf[43 + seat * 40 + i])) for i in range(n)]
            hands.append(cards)
        last_play = [card_id(int(buf[23 + i])) for i in range(int(buf[22]))]
        records = []
        base = 163
        for i in range(n_rec):
            rec = buf[base + i * 22 : base + (i + 1) * 22]
            seat = int(rec[0])
            typ = int(rec[1])
            n_c = int(rec[2])
            cards = [card_id(int(rec[3 + j])) for j in range(n_c)]
            records.append((seat, typ, cards))
        return {
            "n_history": n_rec,
            "landlord_seat": int(buf[1]),
            "acting_seat": int(buf[2]),
            "round_open": bool(buf[3]),
            "last_play_seat": int(buf[4]),
            "bomb_count": int(buf[5]),
            "bottom_cards": [card_id(int(buf[7 + i])) for i in range(int(buf[6]))],
            "hands": hands,
            "doubled": [bool(buf[13 + i]) for i in range(3)],
            "revealed": [bool(buf[16 + i]) for i in range(3)],
            "last_play": last_play,
            "records": records,
        }


def state_x(obs: Dict[str, np.ndarray], mode: str) -> np.ndarray:
    """Return state vector for a given feature mode.

    mode == "dz":     DouZero-compatible state (319 landlord / 430 farmer).
    mode == "ext":    DDZ-Net state: dz (trimmed to valid len) concatenated with x_ext (60).
    mode == "state":  Same as "ext" (canonical DDZ-Net state: 379 landlord / 490 farmer).
    """
    if mode == "dz":
        role = obs["role"]
        return obs["x_dz"][:319] if role == 0 else obs["x_dz"][:430]
    if mode in ("ext", "state"):
        role = obs["role"]
        base = obs["x_dz"][:319] if role == 0 else obs["x_dz"][:430]
        return np.concatenate([base, obs["x_ext"]], axis=0)
    raise ValueError(f"unknown state mode: {mode}")


class SimPoolV3(SimPool):
    """Multi-threaded batched V3 simulation pool with zero-copy NumPy buffers."""

    def __init__(self, n_envs: int = 128, num_threads: int = 8, lib_path: Optional[pathlib.Path] = None):
        super().__init__(n_envs=n_envs, lib_path=lib_path)
        self.num_threads = max(1, int(num_threads))
        c = self.lib
        c.sim_reset_v3_batch.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.c_int, ctypes.POINTER(ctypes.c_int),
        ]
        c.sim_reset_v3_batch.restype = ctypes.c_int
        c.sim_get_obs_v3_batch.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_int,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float), ctypes.c_int,
        ]
        c.sim_get_obs_v3_batch.restype = ctypes.c_int
        c.sim_step_batch.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.c_int, ctypes.c_int,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        ]
        c.sim_step_batch.restype = ctypes.c_int
        c.sim_load_cpp_model.argtypes = [ctypes.c_char_p]
        c.sim_load_cpp_model.restype = ctypes.c_int
        c.sim_bot_action_batch.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_int,
            ctypes.POINTER(ctypes.c_uint64), ctypes.c_int, ctypes.POINTER(ctypes.c_int),
        ]
        c.sim_bot_action_batch.restype = ctypes.c_int

        n = self.n_envs
        self._max_total_actions = n * MAX_ACTIONS
        self._seats = np.empty(n, dtype=np.int32)
        self._roles = np.empty(n, dtype=np.int32)
        self._landlords = np.empty(n, dtype=np.int32)
        self._cards = np.empty((n, V3_CARD_CHANNELS, V3_NUM_RANKS), dtype=np.float32)
        self._z_v3 = np.empty((n, 5, 162), dtype=np.float32)
        self._ctx = np.empty((n, V3_CTX_DIM), dtype=np.float32)
        self._bmask = np.empty((n, V3_BELIEF_DIM), dtype=np.float32)
        self._bknown = np.empty((n, V3_BELIEF_DIM), dtype=np.float32)
        self._btarget = np.empty((n, V3_BELIEF_DIM), dtype=np.float32)
        self._xdz = np.empty((n, DZ_STATE_DIM), dtype=np.float32)
        self._ora = np.empty((n, V3_ORACLE_DIM), dtype=np.float32)
        self._pgap = np.empty(n, dtype=np.float32)
        self._acounts = np.empty(n, dtype=np.int32)
        self._aoffsets = np.empty(n, dtype=np.int32)
        self._acts_v3 = np.empty((self._max_total_actions, V3_ACTION_DIM), dtype=np.float32)
        self._acts_dz = np.empty((self._max_total_actions, ACTION_DZ_DIM), dtype=np.float32)

    def load_cpp_model(self, path: Optional[str]) -> None:
        raw = b"" if not path else str(path).encode("utf-8")
        rc = int(self.lib.sim_load_cpp_model(raw))
        if rc != 0:
            raise RuntimeError(f"sim_load_cpp_model failed rc={rc} path={path}")

    def reset_batch(self, env_indices, seed0s, seed1s, reveal_modes, bid_modes) -> np.ndarray:
        idx = np.ascontiguousarray(env_indices, dtype=np.int32)
        s0 = np.ascontiguousarray(seed0s, dtype=np.uint64)
        s1 = np.ascontiguousarray(seed1s, dtype=np.uint64)
        rm = np.ascontiguousarray(reveal_modes, dtype=np.int32)
        bm = np.ascontiguousarray(bid_modes, dtype=np.int32)
        rc_out = np.empty(len(idx), dtype=np.int32)
        self.lib.sim_reset_v3_batch(
            self.handle, len(idx),
            idx.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
            s0.ctypes.data_as(ctypes.POINTER(ctypes.c_uint64)),
            s1.ctypes.data_as(ctypes.POINTER(ctypes.c_uint64)),
            rm.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
            bm.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
            self.num_threads,
            rc_out.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
        )
        return rc_out

    def get_obs_v3_batch(self, env_indices, need_dz: bool = True, need_oracle: bool = True) -> dict:
        idx = np.ascontiguousarray(env_indices, dtype=np.int32)
        k = len(idx)
        c_f = ctypes.POINTER(ctypes.c_float)
        c_i = ctypes.POINTER(ctypes.c_int)
        null_f = ctypes.cast(0, c_f)
        total = int(self.lib.sim_get_obs_v3_batch(
            self.handle, k, idx.ctypes.data_as(c_i), self.num_threads,
            self._seats.ctypes.data_as(c_i),
            self._roles.ctypes.data_as(c_i),
            self._landlords.ctypes.data_as(c_i),
            self._cards.ctypes.data_as(c_f),
            self._z_v3.ctypes.data_as(c_f),
            self._ctx.ctypes.data_as(c_f),
            self._bmask.ctypes.data_as(c_f),
            self._bknown.ctypes.data_as(c_f),
            self._btarget.ctypes.data_as(c_f),
            self._xdz.ctypes.data_as(c_f) if need_dz else null_f,
            self._ora.ctypes.data_as(c_f) if need_oracle else null_f,
            self._pgap.ctypes.data_as(c_f) if need_oracle else null_f,
            self._acounts.ctypes.data_as(c_i),
            self._aoffsets.ctypes.data_as(c_i),
            self._acts_v3.ctypes.data_as(c_f),
            self._acts_dz.ctypes.data_as(c_f) if need_dz else null_f,
            self._max_total_actions,
        ))
        if total < 0:
            raise RuntimeError(f"sim_get_obs_v3_batch failed rc={total}")
        return {
            "env_indices": idx,
            "seats": self._seats[:k],
            "roles": self._roles[:k],
            "landlords": self._landlords[:k],
            "cards": self._cards[:k],
            "z": self._z_v3[:k],
            "ctx": self._ctx[:k],
            "belief_mask": self._bmask[:k],
            "belief_known": self._bknown[:k],
            "belief_target": self._btarget[:k],
            "x_dz": self._xdz[:k] if need_dz else None,
            "oracle": self._ora[:k] if need_oracle else None,
            "plays_gap": self._pgap[:k] if need_oracle else None,
            "act_counts": self._acounts[:k],
            "act_offsets": self._aoffsets[:k],
            "actions_v3": self._acts_v3[:total],
            "actions_dz": self._acts_dz[:total] if need_dz else None,
        }

    def step_batch(self, env_indices, action_indices, auto_double: bool = False):
        idx = np.ascontiguousarray(env_indices, dtype=np.int32)
        acts = np.ascontiguousarray(action_indices, dtype=np.int32)
        k = len(idx)
        c_i = ctypes.POINTER(ctypes.c_int)
        done = np.zeros(k, dtype=np.int32)
        ll_won = np.zeros(k, dtype=np.int32)
        ll_delta = np.zeros(k, dtype=np.int32)
        bombs = np.zeros(k, dtype=np.int32)
        spring = np.zeros(k, dtype=np.int32)
        seat_deltas = np.zeros((k, 3), dtype=np.int32)
        rc = int(self.lib.sim_step_batch(
            self.handle, k, idx.ctypes.data_as(c_i), acts.ctypes.data_as(c_i),
            1 if auto_double else 0, self.num_threads,
            done.ctypes.data_as(c_i), ll_won.ctypes.data_as(c_i),
            ll_delta.ctypes.data_as(c_i), bombs.ctypes.data_as(c_i),
            spring.ctypes.data_as(c_i), seat_deltas.ctypes.data_as(c_i),
        ))
        if rc != 0:
            raise RuntimeError(f"sim_step_batch failed rc={rc}")
        return done.astype(bool), ll_won.astype(bool), ll_delta, bombs, spring.astype(bool), seat_deltas

    def bot_action_batch(self, env_indices, bot_level: int, seeds) -> np.ndarray:
        idx = np.ascontiguousarray(env_indices, dtype=np.int32)
        sds = np.ascontiguousarray(seeds, dtype=np.uint64)
        out = np.empty(len(idx), dtype=np.int32)
        rc = int(self.lib.sim_bot_action_batch(
            self.handle, len(idx),
            idx.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
            int(bot_level),
            sds.ctypes.data_as(ctypes.POINTER(ctypes.c_uint64)),
            self.num_threads,
            out.ctypes.data_as(ctypes.POINTER(ctypes.c_int)),
        ))
        if rc != 0:
            raise RuntimeError(f"sim_bot_action_batch failed rc={rc}")
        return out
