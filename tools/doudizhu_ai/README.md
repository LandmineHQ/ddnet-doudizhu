# 斗地主 AI 离线训练、蒸馏、PTIE-PPO 后训练与导出框架（V3/V4）

本目录包含斗地主纯神经网络三档 AI（`DDZNN01` v4，驱动 `BASIC`/`ADVANCED`/`EXPERT` 全部三档，零启发式 AI）的完整离线训练、双教师在线蒸馏、PerfectDou PTIE-PPO 自对弈强化学习、AlphaDou 逆向归纳阶段头训练、INT8 量化导出、数值一致性校验与基准对照工具链。

> **运行时零 ML 依赖**：游戏服务端仅通过纯 C++17 推理代码（`src/game/server/doudizhu/bot_nn.{h,cpp}`、`bot_expert.cpp`、`bot.cpp`）加载 `data/doudizhu_ai.bin`；不依赖 PyTorch/ONNX。模型缺失或损坏时统一走最小合法安全兜底（`NO_MODEL`）。全部在线推理与 AI 社交反应输入严格来自 `CBotObservation` 公开字段。

## 一、目录结构

| 文件 | 用途 |
| --- | --- |
| `sim_bridge.cpp` | C-ABI 多线程原生仿真桥接库（CMake 目标 `doudizhu_sim`，`EXCLUDE_FROM_ALL`），直接复用服务端 `ExtractV3State`/`ExtractV3Action`/`CTableSession`/`rules.cpp`，并行批量输出 V3 公开张量、108 维硬约束信念掩码、DouZero 教师输入及训练期专用 180 维全知 oracle 向量 |
| `sim_env.py` | `doudizhu_sim` 的 `ctypes` 零拷贝批量环境封装（`SimPoolV3` 与旧版 `SimPool`），自动查找 `build-release/` 或 `build/` 下的动态库 |
| `model.py` | PyTorch 模型定义：`DDZNetV3`（5.67M/角色：Conv1D + ConvResBlock + `LSTM(162→256)` + `4×640` Pre-LN SiLU ResNet + 108 维公开掩码信念头 + FiLM `2×256` 动作残差头，输出 AlphaDou `[win_logit, q_win, q_loss]`）、`OmniscientCriticV3`（仅训练期使用的全知价值基线）、`PhaseDecisionNetV3`（`2×384` Pre-LN SiLU ResNet 四阶段头）、以及旧版 `DDZCardNet`/`PhaseDecisionNet` 与 DouZero 教师封装 |
| `paths.py` | 仓库相对路径与工作目录解析（支持 `--workdir` 与环境变量 `DDZ_AI_WORKDIR`，默认 `<repo>/ai_work`） |
| `distill_v3.py` | **Stage 1（正交双教师在线蒸馏 + DreamerV3 Symlog + DAgger + 信念预训练）**：`win_logit` 纯对 `DouZero_WP` 做 BCE/Huber/KL/Margin，`q_win/q_loss/EV` 纯对 `DouZero_ADP` 做 Symlog SmoothL1/KL/Margin（消除两位教师梯度冲突）+ DouZero+ 信念 BCE，支持 `--roles all|farmers` 与 `--resume` |
| `rl_v3.py` | **Stage 2（收益感知 PerfectDou PTIE-GAE + AlphaDou + DreamerV3 Symlog + FPDou 交替联盟自对弈 RL）**：`OmniscientCriticV3` Symlog 预热 + 严格两阵营零和收益（`[-16, +16]`）+ 多步 GAE（`λ=0.88`）+ 农民/地主交替更新（`--alt-period`）+ 历史快照/`DouZero_WP`/`DouZero_ADP` 混合联盟 + 阵营独立择优组装 |
| `phase2_datagen.cpp` | **Stage 3 反事实数据生成器与多模型基准器**（CMake 目标 `doudizhu_phase2_datagen`，`EXCLUDE_FROM_ALL`）：多线程同牌配对反事实 rollout 生成 `DDZP2D01` 数据集，并内置 `--eval-vs-model <base.bin> --eval-cand-level ... --eval-base-level ...` 多线程同牌对照与延迟分位数统计 |
| `train_phase2_v3.py` | **Stage 3 阶段头训练**：用 AlphaDou `[win_logit, q_win, q_loss]` 条件值分解 + 成对反事实优势 + 校准胜率 BCE 训练 `PhaseDecisionNetV3`（`bid`/`rob`/`reveal`/`double`） |
| `run_phase2_v3.py` | **Stage 3 逆向归纳流水线编排**：自动按 `double → reveal → rob → bid` 逆序串联数据生成、训练、中间导出与最终 `data/doudizhu_ai.bin` + 单测夹具安装 |
| `export_weights_v3.py` | 将 `DDZNetV3`（v3）或 `DDZNetV3 + PhaseDecisionNetV3`（v4）按行对称 INT8 量化导出为 `DDZNN01` 二进制（约 19.16 MB，CRC32 校验），自动运行 NumPy 精确量化副本校验漂移/argmax 一致率并写出 `src/test/fixtures/doudizhu_ai_ref.json` |
| `distill.py` / `finetune_rl.py` / `train_phase2.py` / `run_phase2.py` / `export_weights.py` | 旧版 v1/v2 兼容流水线脚本（保留供历史复现） |
| `verify_parity.py` / `compare_jsonl.py` | DouZero 特征一致性校验与 `doudizhu_bot_benchmark` JSONL 配对统计工具 |
| `requirements.txt` | 离线训练 Python 依赖（`numpy`、`torch`） |

## 二、二进制格式（`DDZNN01` v4）

- **文件头**：20 字节（`DDZNN01\0` + `uint32 version=4` + `uint32 header_size=20` + `uint32 crc32`）。
- **出牌角色块 × 3**（`landlord`、`landlord_down`、`landlord_up`，合计 `17.01M` 参数）：Conv1D/ConvResBlock 权重、LSTM-256 门权重、4×640 Pre-LN SiLU ResNet、108 维信念头与 FiLM 2×256 动作残差头，全部逐行对称 INT8 + FP32 scale/bias。
- **阶段头块 × 4**（`bid`/`rob`/`reveal`/`double`，合计 `2.66M` 参数）：输入维度 `120 / 128 / 176 / 292`，输出维度 `12 / 6 / 6 / 6`（每合法动作 `[win_logit, q_win, q_loss]`），统一隐层 384、双 Pre-LN SiLU 残差块。
- **兼容性**：线上 `CBotNeuralModel` 同时支持加载 v1/v2（供旧权重头对头基准）与 v3/v4；总文件体积约 19.16 MB。

## 三、环境准备

### 1. 编译离线 C++ 工具

```sh
cmake -S . -B build-release -G Ninja -DCLIENT=OFF -DTOOLS=OFF -DSERVER=ON -DDOWNLOAD_GTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target doudizhu_sim doudizhu_phase2_datagen doudizhu_bot_benchmark testrunner
```

> Windows + MinGW 交叉编译 Rust 时需追加 `-DCMAKE_RUST_COMPILER_TARGET=x86_64-pc-windows-gnu`。

### 2. Python 环境与 DouZero 教师权重

```sh
python -m venv .venv-ai
pip install -r tools/doudizhu_ai/requirements.txt
```

所有大体积中间产物放在仓库外的工作目录（默认 `<repo>/ai_work`，已 `.gitignore`，或通过 `--workdir` / `DDZ_AI_WORKDIR` 指定）。从开源项目 [kwai/DouZero](https://github.com/kwai/DouZero)（Apache-2.0，署名见 `license.txt`）放置教师权重：

```text
<workdir>/teachers/
├── douzero_WP/{landlord,landlord_down,landlord_up}.ckpt
└── douzero_ADP/{landlord,landlord_down,landlord_up}.ckpt
```

## 四、三阶段完整训练与导出流程

以下命令均在仓库根目录执行：

### Stage 1：双教师在线蒸馏 + DAgger + 信念预训练

```sh
python -u tools/doudizhu_ai/distill_v3.py \
  --workdir ai_work \
  --envs 256 --batch-states 192 --micro-batch 96 --max-steps 12000 \
  --lr 8e-4 --eval-every 1500 --eval-deals 200
```

产出 `<workdir>/checkpoints/ddz_v3_distill.pt`。

### Stage 2：收益感知 PerfectDou PTIE-GAE + FPDou 双阵营交替自对弈 RL

```sh
python -u tools/doudizhu_ai/rl_v3.py \
  --workdir ai_work \
  --init-ckpt ai_work/checkpoints/ddz_v3_distill.pt \
  --envs 192 --episodes-per-update 64 --batch-states 768 \
  --max-updates 925 --critic-warmup 45 --alt-period 40 --gae-lam 0.88 \
  --lr 3.5e-5 --kl-coef 0.05 --ppo-coef 1.0 --ppo-clip 0.15 \
  --reveal-frac 0.22 --eval-every 80 --eval-deals 200
```

可选：若地主端经 RL 显著超越教师而双农民端仍有蒸馏空间，可锁定 RL 地主权重并仅对两名农民角色运行定向蒸馏与明牌校准：

```sh
python -u tools/doudizhu_ai/distill_v3.py \
  --workdir ai_work --roles farmers \
  --resume ai_work/checkpoints/ddz_v3_hybrid_init.pt \
  --out-name ddz_v3_final.pt \
  --max-steps 6000 --lr 2.5e-4 --reveal-frac 0.15 --eval-every 1500 --eval-deals 200
```

### Stage 3：逆向归纳 Phase-2 训练与 `DDZNN01` v4 导出安装

```sh
python -u tools/doudizhu_ai/run_phase2_v3.py \
  --workdir ai_work \
  --play-ckpt ai_work/checkpoints/ddz_v3_final.pt \
  --threads 10 \
  --deals-double 12000 --deals-reveal 10000 --deals-rob 12000 --deals-bid 12000 \
  --install-repo-model
```

自动按 `double → reveal → rob → bid` 顺序生成反事实数据、训练 4 个 `PhaseDecisionNetV3` 阶段头，导出 `data/doudizhu_ai.bin`（`DDZNN01` v4）并生成 `src/test/fixtures/doudizhu_ai_ref.json`。

### 验证与离线配对基准

```sh
# 1. C++ 全量单测（含 V4 INT8 <1e-4 逐层一致性与公开信息边界）
./build-release/testrunner --gtest_filter='*DouDizhu*' --gtest_brief=1

# 2. 模型对模型 / 档位对档位多线程配对基准与延迟分位数
./build-release/doudizhu_phase2_datagen \
  --model data/doudizhu_ai.bin \
  --eval-vs-model data/doudizhu_ai.bin \
  --eval-cand-level expert --eval-base-level advanced \
  --deals 400 --threads 8 --seed 20270101

# 3. 完整手牌基准（EXPERT vs ADVANCED，含 0 失败 / 0 回退验证）
./build-release/doudizhu_bot_benchmark --full-hand --deals 400 --threads 8 --seed 20270101
```

完整实测强度与延迟报告见 [docs/doudizhu/ai.md](../../docs/doudizhu/ai.md)。
