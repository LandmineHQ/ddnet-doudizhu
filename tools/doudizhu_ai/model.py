"""PyTorch models for DDZ-Net (Student), DouZero Teachers, and Omniscient Critic."""

from __future__ import annotations

import torch
import torch.nn as nn
import torch.nn.functional as F


# ---------------------------------------------------------------------------
# DouZero Teacher models (exact architecture from kwai/DouZero models.py)
# ---------------------------------------------------------------------------

class _BaseLstmTeacher(nn.Module):
    def __init__(self, state_dim: int):
        super().__init__()
        self.lstm = nn.LSTM(162, 128, batch_first=True)
        self.dense1 = nn.Linear(state_dim + 128, 512)
        self.dense2 = nn.Linear(512, 512)
        self.dense3 = nn.Linear(512, 512)
        self.dense4 = nn.Linear(512, 512)
        self.dense5 = nn.Linear(512, 512)
        self.dense6 = nn.Linear(512, 1)

    def _dense(self, h: torch.Tensor) -> torch.Tensor:
        h = F.relu(self.dense1(h))
        h = F.relu(self.dense2(h))
        h = F.relu(self.dense3(h))
        h = F.relu(self.dense4(h))
        h = F.relu(self.dense5(h))
        return self.dense6(h)

    def forward(self, z, x, return_value=False):
        lstm_out, _ = self.lstm(z)
        lstm_out = lstm_out[:, -1, :]
        if lstm_out.size(0) == 1 and x.size(0) > 1:
            lstm_out = lstm_out.expand(x.size(0), -1)
        h = torch.cat([lstm_out, x], dim=-1)
        value = self._dense(h)
        return {"values": value}

    def forward_grouped(self, z_batch: torch.Tensor, x_flat: torch.Tensor, act_lens):
        """Efficient teacher scoring for a batch of grouped states.

        Args:
            z_batch: (B, 5, 162)
            x_flat:  (sum(act_lens), state_dim)
            act_lens: list of ints or 1-D tensor of length B with action counts.
        """
        lstm_out, _ = self.lstm(z_batch)
        h_last = lstm_out[:, -1, :]  # (B, 128)
        if not torch.is_tensor(act_lens):
            act_lens = torch.tensor(act_lens, dtype=torch.long, device=z_batch.device)
        h_rep = torch.repeat_interleave(h_last, act_lens, dim=0)
        h = torch.cat([h_rep, x_flat], dim=-1)
        return self._dense(h).squeeze(-1)


class LandlordLstmModel(_BaseLstmTeacher):
    def __init__(self):
        super().__init__(state_dim=373)


class FarmerLstmModel(_BaseLstmTeacher):
    def __init__(self):
        super().__init__(state_dim=484)


def load_douzero_teacher(checkpoint_dir: str, device: torch.device, role: str) -> nn.Module:
    model = LandlordLstmModel() if role == "landlord" else FarmerLstmModel()
    ckpt = torch.load(checkpoint_dir, map_location="cpu", weights_only=False)
    state_dict = ckpt.get("model_state_dict", ckpt) if isinstance(ckpt, dict) else ckpt
    cleaned = {}
    for k, v in state_dict.items():
        if isinstance(v, torch.Tensor):
            cleaned[k.replace("module.", "")] = v
    model.load_state_dict(cleaned)
    model.to(device)
    model.eval()
    return model


# ---------------------------------------------------------------------------
# Factorized DDZ-Net Student (state trunk computed ONCE per state + batched action head)
# ---------------------------------------------------------------------------

class DDZCardNet(nn.Module):
    """Factorized dual-head Q-network for one role.

    Role state dims:
        landlord:       319 + 60 = 379
        landlord_down:  430 + 60 = 490
        landlord_up:    430 + 60 = 490
    """

    def __init__(self, role: str):
        super().__init__()
        self.role = role
        self.state_dim = 379 if role == "landlord" else 490
        self.hist_dim = 128
        self.trunk_dim = 384
        self.act_dim = 192

        self.lstm = nn.LSTM(162, self.hist_dim, batch_first=True)
        self.s_in = nn.Linear(self.hist_dim + self.state_dim, self.trunk_dim)
        self.s_b1_fc1 = nn.Linear(self.trunk_dim, self.trunk_dim)
        self.s_b1_fc2 = nn.Linear(self.trunk_dim, self.trunk_dim)
        self.s_b2_fc1 = nn.Linear(self.trunk_dim, self.trunk_dim)
        self.s_b2_fc2 = nn.Linear(self.trunk_dim, self.trunk_dim)
        self.s_proj = nn.Linear(self.trunk_dim, self.act_dim)

        # Action head (action feature dim = 124)
        self.a_fc1 = nn.Linear(124, self.act_dim, bias=False)
        self.a_fc2 = nn.Linear(self.act_dim, self.act_dim)
        self.a_fc3 = nn.Linear(self.act_dim, self.act_dim)
        self.a_out = nn.Linear(self.act_dim, 2)  # [q_wp, q_adp]

    def encode_state(self, z: torch.Tensor, x_state: torch.Tensor) -> torch.Tensor:
        _, (h_n, _) = self.lstm(z)
        h = h_n[-1]  # (B, 128)
        s = F.relu(self.s_in(torch.cat([h, x_state], dim=-1)))
        s = F.relu(s + self.s_b1_fc2(F.relu(self.s_b1_fc1(s))))
        s = F.relu(s + self.s_b2_fc2(F.relu(self.s_b2_fc1(s))))
        return self.s_proj(s)

    def score_actions(self, s_proj: torch.Tensor, x_actions: torch.Tensor) -> torch.Tensor:
        if s_proj.dim() == 1:
            s_proj = s_proj.unsqueeze(0).expand(x_actions.size(0), -1)
        a1 = F.relu(s_proj + self.a_fc1(x_actions))
        a2 = F.relu(self.a_fc2(a1))
        a3 = F.relu(a1 + self.a_fc3(a2))
        return self.a_out(a3)

    def forward(self, z: torch.Tensor, x_state: torch.Tensor, x_actions: torch.Tensor) -> torch.Tensor:
        s_proj = self.encode_state(z, x_state)
        if s_proj.size(0) == 1 and x_actions.size(0) > 1:
            s_proj = s_proj.expand(x_actions.size(0), -1)
        return self.score_actions(s_proj, x_actions)


ORACLE_DIM = 168


class OmniscientCritic(nn.Module):
    """Training-only value network seeing all three hands (never deployed)."""

    def __init__(self, in_dim: int = 162 + 484 + ORACLE_DIM):
        super().__init__()
        self.net = nn.Sequential(
            nn.Linear(in_dim, 512),
            nn.ReLU(),
            nn.Linear(512, 384),
            nn.ReLU(),
            nn.Linear(384, 192),
            nn.ReLU(),
            nn.Linear(192, 2),
        )

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.net(x)


# ---------------------------------------------------------------------------
# Phase 2 non-play decision heads (BIDDING / ROBBING / REVEAL / DOUBLE)
# ---------------------------------------------------------------------------

PHASE_NAMES = ["bid", "rob", "reveal", "double"]
PHASE_SPECS = {
    "bid": (120, 8),
    "rob": (128, 4),
    "reveal": (176, 4),
    "double": (292, 4),
}
PHASE_HIDDEN_DIM = 192


class PhaseDecisionNet(nn.Module):
    """Compact residual MLP predicting per-action [ev_norm, wp_logit] for one phase."""

    def __init__(self, in_dim: int, out_dim: int, hidden_dim: int = PHASE_HIDDEN_DIM, dropout: float = 0.0):
        super().__init__()
        self.in_dim = in_dim
        self.out_dim = out_dim
        self.hidden_dim = hidden_dim
        self.dropout = float(dropout)
        self.fc1 = nn.Linear(in_dim, hidden_dim)
        self.b1_fc1 = nn.Linear(hidden_dim, hidden_dim)
        self.b1_fc2 = nn.Linear(hidden_dim, hidden_dim)
        self.fc_out = nn.Linear(hidden_dim, out_dim)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        h0 = F.relu(self.fc1(x))
        if self.dropout > 0.0 and self.training:
            h0_d = F.dropout(h0, p=self.dropout, training=True)
            t = F.dropout(F.relu(self.b1_fc1(h0_d)), p=self.dropout, training=True)
            h1 = F.relu(h0 + self.b1_fc2(t))
            h1 = F.dropout(h1, p=self.dropout, training=True)
            return self.fc_out(h1)
        h1 = F.relu(h0 + self.b1_fc2(F.relu(self.b1_fc1(h0))))
        return self.fc_out(h1)
