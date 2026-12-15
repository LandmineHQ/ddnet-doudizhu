# 斗地主专家档 AI 离线训练、蒸馏与后训练框架

本目录包含 `EBotLevel::EXPERT`（「AI 老千」）的完整离线训练、蒸馏、RL 后训练、反事实阶段头学习、INT8 量化导出、数值一致性校验与基准对比工具链。

> **运行时零 ML 依赖**：游戏服务端仅使用纯 C++17 推理代码（`src/game/server/doudizhu/bot_nn.{h,cpp}`、`bot_expert.cpp`、`bot.cpp`）加载 `data/doudizhu_ai.bin`；不依赖 PyTorch/ONNX。模型缺失或损坏时自动安全回退到内置纯 C++17 搜索/启发式。全部推理输入严格来自 `CBotObservation` 公开字段。

## 一、目录结构

| 文件 | 用途 |
| --- | --- |
| `sim_bridge.cpp` | C-ABI 原生仿真桥接库（CMake 目标 `doudizhu_sim`，`EXCLUDE_FROM_ALL`），直接驱动服务端 `CTableSession` / `rules.cpp` / `bot.cpp`，返回 DouZero 兼容特征、扩展公开特征及训练期专用 oracle 向量 |
| `sim_env.py` | `doudizhu_sim` 的 `ctypes` 向量化环境封装（`SimPool`、`state_x`），自动查找 `build-release/` 或 `build/` 下的 `.dll`/`.so`/`.dylib` |
| `model.py` | PyTorch 模型定义：`DDZCardNet`（因子化双输出出牌网）、`LandlordLstmModel`/`FarmerLstmModel`（DouZero 教师结构）、`OmniscientCritic`（仅训练期使用的全知价值基线）、`PhaseDecisionNet`（叫分/抢地主/明牌/加倍四阶段残差 MLP） |
| `paths.py` | 仓库相对路径与工作目录解析（支持 `--workdir` 与环境变量 `DDZ_AI_WORKDIR`，默认 `<repo>/ai_work`） |
| `verify_parity.py` | 校验 C++ `sim_bridge` 与独立 Python 参考实现的 DouZero 特征逐元素一致，并执行教师模型对 `ADVANCED` 的基线门槛校验 |
| `distill.py` | **Phase 1 蒸馏**：在线双教师（`douzero_WP` + `douzero_ADP`）蒸馏 + DAgger 自探索，训练 3 个角色出牌网络 `DDZCardNet` |
| `finetune_rl.py` | **Phase 1 RL 后训练**：在真实 C++ 规则引擎上使用 `OmniscientCritic` 方差缩减目标 + 未明牌状态 KL 锚点 + 明牌局混合采样的强化学习微调 |
| `phase2_datagen.cpp` | **Phase 2 反事实数据生成器**（CMake 目标 `doudizhu_phase2_datagen`，`EXCLUDE_FROM_ALL`）：多线程同牌配对反事实 rollout 生成 `DDZP2D01` 数据集，并内置 `--eval-vs-v1` 高手桌直接对比评估 |
| `train_phase2.py` | **Phase 2 阶段头训练**：读取 `DDZP2D01` 数据集，以绝对 EV（MSE+SmoothL1）+ 成对反事实优势 + 校准胜率 BCE 联合损失训练 `bid`/`rob`/`reveal`/`double` 四个头 |
| `run_phase2.py` | **Phase 2 流水线编排**：自动按逆向归纳顺序 `double → reveal → rob → bid` 串联数据生成、训练与中间导出（支持 `--round 1` 正式正则化流程与 `--round 2` 实验性 IBR 迭代） |
| `export_weights.py` | 将 Phase 1（v1）或 Phase 1 + Phase 2（v2）权重按行对称 INT8 量化导出为 `DDZNN01` 二进制（`data/doudizhu_ai.bin`），并同步校验 INT8 漂移与生成 C++ 单测夹具 `src/test/fixtures/doudizhu_ai_ref.json` |
| `compare_jsonl.py` | 对 `doudizhu_bot_benchmark` 产出的两份 JSONL 做同局配对统计（总体 / 同地主 / 异地主三层，双侧精确 McNemar p 值与 95% 置信区间） |
| `requirements.txt` | 离线训练 Python 依赖（`numpy`、`torch`） |

## 二、网络结构与二进制格式（`DDZNN01` v2）

- **Phase 1 出牌网络（`DDZCardNet` × 3 角色）**：
  - 角色：`landlord`（状态维度 `319 + 60 = 379`）、`landlord_down` / `landlord_up`（`430 + 60 = 490`）。
  - 结构：`LSTM(162 → 128)` 处理最近 15 手历史（5×162）→ 2 个 384 维残差 MLP 块 → `s_proj(192)`（每状态仅算一次）→ 与 124 维动作特征经因子化动作头融合，输出 `[WP, ADP]`。
- **Phase 2 非出牌阶段头（`PhaseDecisionNet` × 4 阶段）**：
  - 维度：`bid` `120 → 8`（4 动作 × `[ev, wp_logit]`）、`rob` `128 → 4`、`reveal` `176 → 4`、`double` `292 → 4`，统一隐层宽度 192、单残差块。
  - 特征全部来自公开信息（96 维手牌结构摘要 + 阶段公开桌况），由 `src/game/server/doudizhu/bot_nn.cpp` 与 `phase2_datagen.cpp` 共享同一提取器。
- **量化与封装**：`DDZNN01\0` 20 字节头（magic + version + header_size + CRC32）+ 逐行对称 INT8 权重与 FP32 行缩放/偏置；线上 C++ 加载期校验 CRC 与维度并预反量化，约 3.76 MB。

## 三、环境准备

### 1. 编译离线 C++ 工具

这些目标均标记 `EXCLUDE_FROM_ALL`，不影响默认服务端构建与 CI 发布包：

```sh
cmake -S . -B build-release -G Ninja -DCLIENT=OFF -DTOOLS=OFF -DSERVER=ON -DDOWNLOAD_GTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target doudizhu_sim doudizhu_phase2_datagen doudizhu_bot_benchmark testrunner
```

> Windows + MinGW 交叉编译 Rust 时需追加 `-DCMAKE_RUST_COMPILER_TARGET=x86_64-pc-windows-gnu`。

### 2. 安装 Python 依赖

建议使用独立虚拟环境（GPU 训练请按本机 CUDA 版本安装对应 PyTorch wheel）：

```sh
python -m venv .venv-ai
# 激活环境后：
pip install -r tools/doudizhu_ai/requirements.txt
```

### 3. 准备工作目录与 DouZero 教师权重

所有大体积训练中间产物（教师权重、PyTorch `.pt` checkpoint、反事实 `.bin` 数据集）均放在仓库跟踪范围之外的工作目录，默认 `<repo>/ai_work`（已加入 `.gitignore`），也可通过 `--workdir <dir>` 或环境变量 `DDZ_AI_WORKDIR` 指定。

从开源项目 [kwai/DouZero](https://github.com/kwai/DouZero)（Apache-2.0，署名见仓库根目录 `license.txt`）获取预训练权重并按如下布局放置：

```text
<workdir>/teachers/
├── douzero_WP/
│   ├── landlord.ckpt
│   ├── landlord_down.ckpt
│   └── landlord_up.ckpt
└── douzero_ADP/
    ├── landlord.ckpt
    ├── landlord_down.ckpt
    └── landlord_up.ckpt
```

## 四、完整训练与导出流程

以下命令均在仓库根目录执行（可使用 `--workdir` 或 `DDZ_AI_WORKDIR` 指定工作目录）。

### 步骤 1：特征一致性与教师门槛检查

```sh
python tools/doudizhu_ai/verify_parity.py --workdir ai_work --states 500 --deals 200
```

只检查 C++ 与 Python 特征一致而不跑教师对局时可加 `--skip-teacher`。

### 步骤 2：Phase 1 双教师在线蒸馏（出牌主干）

```sh
python tools/doudizhu_ai/distill.py \
  --workdir ai_work \
  --envs 128 --batch-states 192 --max-steps 6000 \
  --lr 1e-3 --epsilon 0.04 --eval-every 600 --eval-deals 100
```

产出最优模型 `<workdir>/checkpoints/student_distill.pt`。

### 步骤 3（可选）：Phase 1 RL 后训练

以蒸馏模型为初始化，在真实 C++ 规则引擎里混入明牌局与多种对手组合进行后训练（`OmniscientCritic` 仅训练期使用，不导出）：

```sh
python tools/doudizhu_ai/finetune_rl.py \
  --workdir ai_work \
  --init-ckpt ai_work/checkpoints/student_distill.pt \
  --envs 64 --max-updates 400 --lr 1.5e-4 --kl-coef 0.6 --reveal-frac 0.35
```

产出 `<workdir>/checkpoints/student_rl.pt`（须在未参与训练的开发集确认无退化后再采用；当前随仓库发布的权重直接选用验证表现最优的 `student_distill.pt` 作为 Phase 1 基座）。

### 步骤 4：Phase 2 逆向归纳反事实训练（叫分 / 抢地主 / 明牌 / 加倍）

一条命令跑完 Round 1（逆序 `double → reveal → rob → bid`，带正则化 `lr=5e-4, weight_decay=5e-3, dropout=0.25`，并自动安装导出到 `data/doudizhu_ai.bin` 与单测夹具）：

```sh
python tools/doudizhu_ai/run_phase2.py \
  --round 1 --workdir ai_work --threads 8 --install-repo-model
```

如需分步手动执行或调整单阶段参数，可直接调用 `doudizhu_phase2_datagen` 与 `train_phase2.py`：

```sh
# 示例：单独生成 double 反事实数据集并训练
./build-release/doudizhu_phase2_datagen --stage double --deals 24000 --threads 8 \
  --seed 1000001 --model ai_work/phase2/v1_phase1.bin --out ai_work/phase2/r1_double.bin \
  --enable-heads none --mix-adv-ratio 0.50 --adv-worlds 6 --force-reveal-prob 0.25

python tools/doudizhu_ai/train_phase2.py \
  --stage double --data ai_work/phase2/r1_double.bin \
  --ckpt ai_work/phase2/phase2_r1_reg.pt --epochs 35 --lr 5e-4 --weight-decay 5e-3 --dropout 0.25
```

> **关于风控护栏与 Round 2**：
> - `train_phase2.py`、`phase2_datagen.cpp` 与服务端 `src/game/server/doudizhu/bot.cpp` 保持同一组风控参数（`WP_BONUS=0.8`、抢地主 `ΔEV > 0.30`、明牌 `ΔEV > 0.80 && WP ≥ 0.65`、加倍 `ΔEV > 0.50 && WP ≥ 0.58`）；若调参须三处同步。
> - `run_phase2.py --round 2` 提供实验性 Iterated Best Response 迭代。实测中 Round 2 容易在三家均采用学习型叫抢时出现过度叠倍、导致高手桌收益回落，因此正式发布版本采用 Round 1 正则化模型（`phase2_r1_reg.pt`）。

### 步骤 5：量化导出与 C++ 单元测试校验

```sh
python tools/doudizhu_ai/export_weights.py \
  --ckpt ai_work/checkpoints/student_distill.pt \
  --phase2-ckpt ai_work/phase2/phase2_r1_reg.pt \
  --phase2-data-dir ai_work/phase2 \
  --out data/doudizhu_ai.bin \
  --fixture src/test/fixtures/doudizhu_ai_ref.json

./build-release/testrunner --gtest_filter='*DouDizhu*' --gtest_brief=1
```

`DouDizhuExpert.NeuralModelLoadsAndMatchesReferenceParity` 会校验全部 3 个出牌角色网与 4 个阶段头的 C++ INT8 输出与 Python 量化副本差异 `< 1e-4`、与 FP32 的 drift 满足阈值；`PhaseFeatureExtractorsRespectPublicContract` 校验未公开手牌改动不影响任何特征或决策。

### 步骤 6：离线配对基准与统计对比

```sh
# 全手基准（允许叫抢改变地主），评估 v2 对 ADVANCED
./build-release/doudizhu_bot_benchmark --full-hand --deals 400 --threads 6 --seed 20270101 \
  --out ai_work/bench/v2_20270101.jsonl --summary ai_work/bench/v2_20270101.json

# 同局配对比较两份基准 JSONL（例如 v2 vs v1）
python tools/doudizhu_ai/compare_jsonl.py \
  ai_work/bench/v2_20270101.jsonl ai_work/bench/v1_20270101.jsonl "v2 vs v1 (20270101)"

# 高手桌直接对比（1 席 v2 对 2 席 v1）
./build-release/doudizhu_phase2_datagen --eval-vs-v1 --deals 400 --threads 6 \
  --seed 20270101 --model data/doudizhu_ai.bin
```

完整的基准实测数字与设计边界见 [docs/doudizhu/ai.md](../../docs/doudizhu/ai.md)。
