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


# ---------------------------------------------------------------------------
# V3 Architecture (DDZNN02): 1D-Conv Card Matrix + LSTM-256 + Pre-LN SiLU
# ResNet Trunk + DouZero+ Public-Masked Belief Head + FiLM Action Interaction
# Head + AlphaDou Factorized Outputs [win_logit, q_win, q_loss]
# ---------------------------------------------------------------------------

V3_CARD_CHANNELS = 36
V3_NUM_RANKS = 15
V3_HIST_DIM = 162
V3_CTX_DIM = 160
V3_BELIEF_DIM = 108
V3_ACTION_DIM = 156
V3_ORACLE_DIM = 180

V3_CONV_CH = 96
V3_CONV_EMB = 320
V3_LSTM_HID = 256
V3_TRUNK_DIM = 640
V3_TRUNK_BLOCKS = 4
V3_BELIEF_HID = 256
V3_ACT_DIM = 256
V3_ACT_BLOCKS = 2
V3_PHASE_HIDDEN_DIM = 384


class _ConvResBlock1D(nn.Module):
    """Pre-activated channel-last LayerNorm + SiLU 1D residual block over 15 ranks."""

    def __init__(self, channels: int):
        super().__init__()
        self.ln1 = nn.LayerNorm(channels)
        self.conv1 = nn.Conv1d(channels, channels, kernel_size=3, padding=1)
        self.ln2 = nn.LayerNorm(channels)
        self.conv2 = nn.Conv1d(channels, channels, kernel_size=3, padding=1)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        # x: (B, C, 15)
        h = self.ln1(x.transpose(1, 2)).transpose(1, 2)
        h = self.conv1(F.silu(h))
        h = self.ln2(h.transpose(1, 2)).transpose(1, 2)
        h = self.conv2(F.silu(h))
        return x + h


class _MlpResBlock(nn.Module):
    """Pre-LayerNorm + SiLU residual MLP block."""

    def __init__(self, dim: int, dropout: float = 0.0):
        super().__init__()
        self.ln = nn.LayerNorm(dim)
        self.fc1 = nn.Linear(dim, dim)
        self.fc2 = nn.Linear(dim, dim)
        self.dropout = float(dropout)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        h = F.silu(self.fc1(self.ln(x)))
        if self.dropout > 0.0 and self.training:
            h = F.dropout(h, p=self.dropout, training=True)
        h = self.fc2(h)
        if self.dropout > 0.0 and self.training:
            h = F.dropout(h, p=self.dropout, training=True)
        return x + h


def symlog(x: torch.Tensor) -> torch.Tensor:
    """DreamerV3 symmetric logarithm: sign(x) * ln(1 + |x|)."""
    return torch.sign(x) * torch.log1p(torch.abs(x))


def symexp(x: torch.Tensor) -> torch.Tensor:
    """Inverse of symlog."""
    return torch.sign(x) * torch.expm1(torch.abs(x))


class DDZNetV3(nn.Module):
    """Unified high-capacity Dou Dizhu play network (~5.65M params/role).

    Outputs per legal action:
      q[:, 0] = win_logit   -> p_win = sigmoid(win_logit)
      q[:, 1] = q_win       -> expected normalized score conditioned on winning
      q[:, 2] = q_loss      -> expected normalized score conditioned on losing
    And per state (auxiliary DouZero+ opponent modeling):
      belief_logits (B, 108), masked belief_probs (B, 108).
    """

    def __init__(self, role: str):
        super().__init__()
        self.role = role

        # Card matrix 1D-Conv encoder over 15 ranks
        self.conv_in = nn.Conv1d(V3_CARD_CHANNELS, V3_CONV_CH, kernel_size=3, padding=1)
        self.conv_b1 = _ConvResBlock1D(V3_CONV_CH)
        self.conv_b2 = _ConvResBlock1D(V3_CONV_CH)
        self.conv_ln = nn.LayerNorm(V3_CONV_CH)
        self.conv_proj = nn.Linear(V3_CONV_CH * V3_NUM_RANKS, V3_CONV_EMB)
        self.conv_proj_ln = nn.LayerNorm(V3_CONV_EMB)

        # History LSTM encoder
        self.lstm = nn.LSTM(V3_HIST_DIM, V3_LSTM_HID, batch_first=True)

        # State residual trunk (4 x 640 Pre-LN SiLU)
        self.s_in = nn.Linear(V3_CONV_EMB + V3_LSTM_HID + V3_CTX_DIM, V3_TRUNK_DIM)
        self.s_blocks = nn.ModuleList([_MlpResBlock(V3_TRUNK_DIM) for _ in range(V3_TRUNK_BLOCKS)])
        self.s_ln = nn.LayerNorm(V3_TRUNK_DIM)

        # DouZero+ public-masked opponent belief head + state enrichment
        self.b_fc1 = nn.Linear(V3_TRUNK_DIM, V3_BELIEF_HID)
        self.b_out = nn.Linear(V3_BELIEF_HID, V3_BELIEF_DIM)
        self.b_back = nn.Linear(V3_BELIEF_DIM, V3_TRUNK_DIM)
        self.s_final_ln = nn.LayerNorm(V3_TRUNK_DIM)

        # FiLM conditioning into action head
        self.s_bias = nn.Linear(V3_TRUNK_DIM, V3_ACT_DIM)
        self.s_scale = nn.Linear(V3_TRUNK_DIM, V3_ACT_DIM)

        # Per-action residual interaction head
        self.a_in = nn.Linear(V3_ACTION_DIM, V3_ACT_DIM, bias=False)
        self.a_blocks = nn.ModuleList([_MlpResBlock(V3_ACT_DIM) for _ in range(V3_ACT_BLOCKS)])
        self.a_ln = nn.LayerNorm(V3_ACT_DIM)
        self.a_out = nn.Linear(V3_ACT_DIM, 3)

    def encode_state(
        self,
        cards: torch.Tensor,
        z: torch.Tensor,
        ctx: torch.Tensor,
        belief_mask: torch.Tensor,
        belief_known: torch.Tensor,
    ):
        """Encode state ONCE -> (s_bias, s_scale, belief_logits, belief_probs)."""
        c = self.conv_in(cards)
        c = self.conv_b1(c)
        c = self.conv_b2(c)
        c = F.silu(self.conv_ln(c.transpose(1, 2)).transpose(1, 2))
        c_flat = c.reshape(c.size(0), -1)
        c_emb = F.silu(self.conv_proj_ln(self.conv_proj(c_flat)))

        _, (h_n, _) = self.lstm(z)
        h = h_n[-1]

        s = self.s_in(torch.cat([c_emb, h, ctx], dim=-1))
        for blk in self.s_blocks:
            s = blk(s)
        s = self.s_ln(s)

        belief_logits = self.b_out(F.silu(self.b_fc1(s)))
        belief_probs = belief_mask * belief_known + (1.0 - belief_mask) * torch.sigmoid(belief_logits)

        s_enriched = self.s_final_ln(s + self.b_back(belief_probs))
        s_bias = self.s_bias(s_enriched)
        s_scale = 1.0 + 0.5 * torch.tanh(self.s_scale(s_enriched))
        return s_bias, s_scale, belief_logits, belief_probs

    def score_actions(
        self,
        s_bias: torch.Tensor,
        s_scale: torch.Tensor,
        x_actions: torch.Tensor,
    ) -> torch.Tensor:
        if s_bias.dim() == 1:
            s_bias = s_bias.unsqueeze(0).expand(x_actions.size(0), -1)
            s_scale = s_scale.unsqueeze(0).expand(x_actions.size(0), -1)
        a = F.silu(s_bias + self.a_in(x_actions) * s_scale)
        for blk in self.a_blocks:
            a = blk(a)
        return self.a_out(self.a_ln(a))

    def forward(
        self,
        cards: torch.Tensor,
        z: torch.Tensor,
        ctx: torch.Tensor,
        belief_mask: torch.Tensor,
        belief_known: torch.Tensor,
        x_actions: torch.Tensor,
    ):
        s_bias, s_scale, belief_logits, belief_probs = self.encode_state(
            cards, z, ctx, belief_mask, belief_known
        )
        if s_bias.size(0) == 1 and x_actions.size(0) > 1:
            s_bias = s_bias.expand(x_actions.size(0), -1)
            s_scale = s_scale.expand(x_actions.size(0), -1)
        q = self.score_actions(s_bias, s_scale, x_actions)
        return q, belief_logits, belief_probs

    @staticmethod
    def decision_score(q: torch.Tensor) -> torch.Tensor:
        """Combined AlphaDou + DreamerV3 Symlog utility from [win_logit, q_win, q_loss]."""
        pw = torch.sigmoid(q[:, 0])
        ev = pw * q[:, 1] + (1.0 - pw) * q[:, 2]
        return (2.0 * pw - 1.0) + 0.32 * symlog(ev)


class OmniscientCriticV3(nn.Module):
    """Training-only PerfectDou PTIE critic seeing full 3-hand oracle + public context.

    Predicts [win_logit, v_win, v_loss] for the acting seat's camp.
    """

    def __init__(self):
        super().__init__()
        in_dim = V3_ORACLE_DIM + V3_CTX_DIM + V3_HIST_DIM
        self.fc_in = nn.Linear(in_dim, 512)
        self.b1 = _MlpResBlock(512)
        self.b2 = _MlpResBlock(512)
        self.ln = nn.LayerNorm(512)
        self.fc_out = nn.Linear(512, 3)

    def forward(self, oracle: torch.Tensor, ctx: torch.Tensor, z_last: torch.Tensor) -> torch.Tensor:
        h = self.fc_in(torch.cat([oracle, ctx, z_last], dim=-1))
        h = self.b1(h)
        h = self.b2(h)
        return self.fc_out(self.ln(h))


PHASE_SPECS_V3 = {
    "bid": (120, 12),    # 4 actions x [win_logit, q_win, q_loss]
    "rob": (128, 6),     # 2 actions x [win_logit, q_win, q_loss]
    "reveal": (176, 6),  # 2 actions x [win_logit, q_win, q_loss]
    "double": (292, 6),  # 2 actions x [win_logit, q_win, q_loss]
}


class PhaseDecisionNetV3(nn.Module):
    """Upgraded Pre-LN SiLU residual MLP predicting per-action [win_logit, q_win, q_loss]."""

    def __init__(
        self,
        in_dim: int,
        out_dim: int,
        hidden_dim: int = V3_PHASE_HIDDEN_DIM,
        dropout: float = 0.0,
    ):
        super().__init__()
        self.in_dim = in_dim
        self.out_dim = out_dim
        self.hidden_dim = hidden_dim
        self.fc1 = nn.Linear(in_dim, hidden_dim)
        self.b1 = _MlpResBlock(hidden_dim, dropout=dropout)
        self.b2 = _MlpResBlock(hidden_dim, dropout=dropout)
        self.ln = nn.LayerNorm(hidden_dim)
        self.fc_out = nn.Linear(hidden_dim, out_dim)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        h = self.fc1(x)
        h = self.b1(h)
        h = self.b2(h)
        return self.fc_out(self.ln(h))
