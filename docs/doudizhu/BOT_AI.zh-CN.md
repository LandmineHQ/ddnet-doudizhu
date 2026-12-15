# 斗地主服务端 AI：算法、档位与实测

> [!NOTE]
> 本文为早期两档（基础档 / 高级档）开发与验收记录。当前版本已扩展为三档 AI，并加入纯 C++17 量化神经网络专家档「AI 老千」（含学习型出牌与叫分/抢地主/明牌/加倍决策头）及 `tools/doudizhu_ai/` 离线训练框架；最新架构与基准实测请见 [AI 档位与决策](ai.md)。

本文说明 `sv_ddz_bots` 驱动的两档服务端 AI：基础档（`sv_ddz_bot_level 0`）与高级档（`sv_ddz_bot_level 1`），包括文献依据、实际算法、信息边界、配置语义、日志字段和已完成的实测。文中区分“已实现”“已实测”和“未验证”，结论强度按证据给出，不外推到未测场景。

## 1. 三条可选路线与训练依赖

### 1.1 确定化蒙特卡洛（本实现采用）

Powley、Whitehouse 和 Cowling 在 2011 年 IEEE CIG 的论文中，把斗地主这类不完全信息牌类建模为对隐藏牌的多次采样，再在每个采样世界内做完全信息搜索，并用约 20 个确定化世界观察到收益递减。该路线只需要规则引擎和评估函数，不需要训练数据和 GPU。DOI：`10.1109/CIG.2011.6031993`。

作者同时指出两个固有问题：不同世界的最优动作可能互相冲突，需要策略融合；采样分布若偏离真实对手，搜索会系统性偏向错误的假设。本实现只做了“按公开信息过滤不可能世界”，没有做策略融合，也没有为对手行为建概率模型，这两点在 §6 说明。

### 1.2 DouZero（未采用）

Zha 等人在 ICML 2021 提出 DouZero，用深度蒙特卡洛从自对弈中学习价值网络，训练需要大量自我对局和 GPU 时间，推断时依赖训练好的网络权重。当前仓库没有训练数据、没有权重、也不引入深度学习依赖，因此不能复现该强度。论文页面：`https://proceedings.mlr.press/v139/zha21a.html`。

### 1.3 AP-MCTS（未采用）

Zhang 等人在 IJCAI 2021 提出 AP-MCTS，同样依赖训练得到的策略网络与价值网络来引导树搜索。缺少训练产物时无法使用。论文页面：`https://www.ijcai.org/proceedings/2021/0470`。

因此本实现选择“公开信息下的确定化多世界采样 + 启发式多步 playout”。这是可离线运行、可解释、可测耗时的方案，强度上限低于上述训练型方法，文中不把它们混为一谈。

## 2. 两档的实际算法

### 2.1 共用部分

两档都在 `CTableSession` 的真实规则之上工作，由控制器把座位状态整理成只读观测 `CBotObservation`，再由 `ChooseBotAction()` 返回一个动作，控制器通过 `Session.Bid/Rob/DeclineRob/Reveal/DeclineReveal/Play/Pass/Double` 这些校验过的入口应用。AI 不能直接改牌局状态。

叫分、抢地主、明牌三个阶段两档共用同一套判断：`HandStrength()` 估计 17 张手牌的强度，按阈值决定叫几分、是否抢、是否明牌。明牌会翻倍，因此阈值偏保守。由于这三阶段完全一致，同一次发牌在两档下必然得到同一个地主，这一点被基准当作不变量断言。

### 2.2 基础档

出牌阶段用 `EstimateRemainingPlays()` 估计打出某手牌后剩余手牌还需要几手，再叠加结构评估与控牌奖励，枚举当前合法回应并选分数最高者。它保留炸弹（不轻易拆）、在队友即将走完时让牌，并在能一次走完时直接走完。它不推断对手手牌，因此无法判断“领出这手会不会正好被对手压死”。

### 2.3 高级档

高级档只在出牌阶段替换决策，流程如下：

1. 用标准 54 张牌扣除自己的手牌和所有已公开打出的牌，得到未见牌池。
2. 按另外两个座位的剩余牌数随机分配未见牌，得到一个“世界”；重复采样直到达到 `sv_ddz_bot_worlds`。
3. 用公开动作历史反向重放每个世界：若某座位在当时明明有普通牌可压却选择 Pass，则该世界被拒绝。找不到任何世界时放宽这条假设重试，避免把“故意留牌”的真实世界全部排除。
4. 根候选来自真实规则引擎的 `LegalResponses()`，因此最终动作一定是合法的。根候选按启发式排序后取前 `m_MaxCandidates = 10` 个，随后保证至少保留一个炸弹候选，需要时再追加一个 Pass 候选，因此实际候选数**可以达到 11**；实测日志里的 `candidates` 出现过 1–11，均值 4.1。
5. 每个候选在每个世界里做多步 playout，深度 `sv_ddz_bot_depth`、每世界每候选 playout 数 `sv_ddz_bot_playouts`，总节点不超过 `sv_ddz_bot_nodes`。
6. 终局按阵营胜负评价，深度截断时按剩余手数差评价；取平均价值最高的候选。
7. 预算耗尽、未见牌数量不一致、或没有任何世界存活时，回退基础档并在日志标记 `fallback=1`。回退表示本次没有完成搜索，不等于回退后的动作必然与基础档相同：候选集与状态在回退点可能已经不同。

这套搜索是“多世界 + 多步前瞻”，不是完整 UCT：没有树的上置信界选择，也没有训练得到的价值函数；playout 内部仍是启发式策略，领出倾向多出牌、跟牌倾向最小可压，对拆牌代价的评估有限。

### 2.3.1 验收脚手架的两处改动

两处都不在产品决策路径上，只影响自动化验收能否按时推进：

- **真人无牌可压时点 Pass**。`DriveInputForTest()` 原来在牌桌上没有选中任何牌时既不选牌也不确认，真人座位就只能等 1500 tick 的回合超时，表现为 Bot 每 31 秒才推进一手。现在该分支通过真实按钮路径（投影里的 `Pass` 标签 + `CLayout::ButtonOffset` + `TryPressButton`）点击 Pass，与客户端点击产生同一个动作。冻结窗口本身未改动：`UpdateFreezeWindows` 把 1500 tick 换算成客户端的 `FreezeStart/FreezeEnd`，非当前回合的座位显示 0/0 是设计。
- **服务端记录结算**。`hand finished` 原来只经 `SendChatTarget` 送到客户端聊天，服务端日志没有结算事件，探针只能数到 0 手。现在在 `SETTLING → LOBBY` 转移处补一条 `log_info("doudizhu", "hand finished; winner=… landlord=… landlord_won=… multiplier=…")`，与座位释放、回到大厅的日志同行相邻，探针与人工读日志都能直接对齐。

投影检查器另有一条规则随实现调整：`played-card` 不是静止的，`PLAY_ANIM_TICKS = 12` 内会从出牌座位滑到桌面中心，因此座位视角的 dump 允许牌在动画中间位置（必须落在该座位到中心的线段上），而“牌确实落到了桌面”由带 tick 的历史快照 `projection-viewer<seat>-client<n>-t<tick>-step<n>.csv` 断言至少一次。旁观视角仍要求牌已在中心。

### 2.4 信息边界

`CBotObservation` 只包含：自己的手牌、各座位剩余牌数、公开动作历史、上一手牌与出牌座位、当前叫分与地主、明牌/加倍标记、以及地主确定后的底牌。搜索在本地副本上推演，不读取其他座位的真实手牌，也不写回真实 `CTableSession`。基准中的 `ObservationFromSession()` 遵守同一约束，因此测试路径与产品路径的信息集一致。

## 3. 配置项

| 变量 | 默认 | 含义 |
| --- | --- | --- |
| `sv_ddz_bots` | 0 | 开启服务端 Bot 填空位；`sv_ddz_test_auto` 为 1 时 Bot 路径被跳过 |
| `sv_ddz_bot_level` | 1 | 全局档位，0 基础、1 高级 |
| `sv_ddz_bot_level_seat0/1/2` | -1 | 单座位覆盖，-1 继承全局 |
| `sv_ddz_bot_worlds` | 8 | 每次高级决策采样的未见牌世界数 |
| `sv_ddz_bot_playouts` | 2 | 每世界每候选的 playout 次数 |
| `sv_ddz_bot_depth` | 24 | 单次 playout 的最大步数 |
| `sv_ddz_bot_nodes` | 12000 | 单次高级决策的节点预算 |

根候选上限 10 写在代码里，没有单独配置项。

档位在座位成为 Bot 的那一刻固定，存放在 `m_aBotLevel`。运行中修改 `sv_ddz_bot_level` 不会切换正在进行的手牌策略；需要该座位被真人接管后再交回 Bot，或重新入座，才会按新配置解析。这样同一手牌不会出现两种预算与两种策略混用，日志也可复现。

## 4. 思考时间与计算耗时

`CBotThinkGate::THINK_TICKS` 固定为 50 tick，即 50 Hz 下 1 秒。这是每个 Bot 回合开始前的最短等待，用来让真人看清上一步，不是决策耗时的上限，也不是 AI“思考了 1 秒”。真实计算耗时另计，见 §5。

## 5. 实测结果

环境：本机 Windows，MinGW 构建，单进程 testrunner，默认搜索参数 `worlds=8 playouts=2 depth=24 nodes=12000`，根候选上限 10。

### 5.1 单局面决策耗时

地主开局 20 张手牌的同一局面上重复 10 次：

| 指标 | 数值 |
| --- | --- |
| 基础档单次 | 1.786 ms |
| 高级档平均 | 4.944 ms |
| 最小 / 最大 | 4.592 / 5.369 ms |
| 平均节点 / 模拟 | 3711.9 / 160.0 |
| 最大深度 | 24 |

该数字只代表这一个局面在空闲进程中的表现，不能外推为所有局面或 128 客户端负载下的延迟上界。

### 5.2 对称自对弈

基准 `DISABLED_AdvancedVsBasicSelfPlayBenchmark` 对每个发牌跑三次部署：

- A：轮换座位高级，另两座基础。
- B：轮换座位基础，另两座高级。
- C：三座全基础，作为基线。

A 与 C 只差轮换座位一个决策者，地主、手牌、对手都相同，因此二者的配对差可归因于该座位的档位。B 与 C 同时换两个座位，只作辅助。

> 本节的表格是历史运行记录（当时的 build 与当时的预算），不是本文修订时重跑的结果。结论强度按 §5.2 末尾的限定理解。

默认种子、100 个发牌（300 手）：

| 指标 | 数值 |
| --- | --- |
| 有效结算 | 300 / 300 |
| 动作拒绝 / 地主不一致 | 0 / 0 |
| 单座位配对得分均值 | +1.110，95% CI [-0.032, 2.252] |
| 配对胜负（高级 / 基础） | 63 / 49 |
| 仅高级获胜 / 仅基础获胜 | 18 / 4 |
| McNemar 精确检验 | p = 0.0043 |
| 两高级座位对基线得分均值 | +0.630，95% CI [-0.851, 2.111] |
| 加倍次数（高级 / 基础，按座位手数） | 1/300 vs 16/600 |

第二个独立种子（`DDZ_BENCHMARK_SEED=1`）、同样 100 个发牌：

| 指标 | 数值 |
| --- | --- |
| 有效结算 | 300 / 300 |
| 动作拒绝 / 地主不一致 | 0 / 0 |
| 单座位配对得分均值 | +0.400，95% CI [-0.586, 1.386] |
| 仅高级获胜 / 仅基础获胜 | 18 / 12 |
| McNemar 精确检验 | p = 0.3616 |

合并两个种子的不一致对：36 : 16，McNemar p = 0.0078。

结论按证据分级：两个种子的方向一致（高级在配对胜负中占优），默认种子的差异达到常规显著水平，第二个种子单独看不显著，合并后显著。得分均值在两个种子中都为正但置信区间跨 0，说明分数受少数高倍数局影响较大，不能作为强证据。因此可以说“高级档在当前启发式基线上测得方向一致的胜率优势”，不能说“已证明稳定压倒基础档”，更不能称为 DouZero 级强度。

自身耗时：默认种子 300 手共 10016.8 ms 高级决策时间，墙钟 12555.0 ms；第二种子 12552.2 ms / 15509.8 ms。平均每手约 33–42 ms 的高级决策总耗时，摊到每次出牌决策约数毫秒。

### 5.3 服务端双档实际运行

两档各跑一次真实服务端，配置只差 `sv_ddz_bot_level`、`sv_name`、Econ 密码与日志名，其余开关、地图、端口一致。跑法见 §8。每个运行 120 秒，一个未修改的客户端由 `sv_ddz_test_input` 的合成输入走完资源加载、入座、Ready，另两个座位由产品 Bot 路径驱动。

| 指标 | ai-basic-03（`sv_ddz_bot_level 0`） | ai-advanced-01（`sv_ddz_bot_level 1`） |
| --- | --- | --- |
| 运行时长 | 120 s | 120 s |
| 资源加载 start / done | 1 / 1 | 1 / 1 |
| 真人入座 `seat assigned` | 4 | 3 |
| 结算手数 `hand finished` | 3 | 2 |
| Bot 动作总数 | 81 | 87 |
| Bot 档位 | 全部 `level=basic` | 全部 `level=advanced` |
| 等待 50 tick 的动作 | 81 / 81 | 87 / 87 |

这里的 50 tick（`CBotThinkGate::THINK_TICKS`，50 Hz 下 1 秒）是**动作展示节奏**：动作在决定之后等满这一窗口才应用，目的是让玩家看清 AI 出的是什么牌。它不是计算时限；真正的计算预算是 `sv_ddz_bot_nodes`，而实测节点消耗远未触及该上限。
| 规则拒绝 `bot action rejected` | 0 | 0 |
| 搜索回退 `bot search fallback` | 0 | 0 |
| 真人 Pass 按钮驱动次数 | 12 | 15 |
| projection checker | PASS（3 dumps） | PASS（3 dumps） |

出牌阶段的搜索量能直接区分两档（`state=playing` 的动作）：

| 指标 | 基础档 65 次动作 | 高级档 75 次动作 |
| --- | --- | --- |
| `worlds` | 0（全部） | 1–8，均值 7.7 |
| `candidates` | 1（全部） | 1–11，均值 4.1 |
| `sims` | 0（全部） | 2–176，均值 64.0 |
| `depth` | 0（全部） | 9–24，均值 22.1 |
| `nodes` | 0（全部） | 24–4223，均值 1220.0 |

高级档的 `worlds` 会降到 1–7 而非常驻 8，来自 §2.3 第 3 步的历史过滤：该次决策有 21.5 个世界（中位数 31）因“有普通牌可压却 Pass”被排除，存活世界不足 8 个时按存活数搜索，`fallback=0` 说明没有一次需要退回基础档。`rejected` 字段是被过滤的世界数，与 `bot action rejected`（规则拒绝的动作，本两档均为 0）不是一回事，读日志时不应合并统计。

叫分、抢地主、明牌的动作记录里 `worlds/sims/nodes` 全为 0，因为三阶段两档共用 `HandStrength()` 启发式，不做搜索，这是设计如此而非预算未生效。

这两个运行证明的是：档位配置真的改变服务端决策路径、搜索确实运行、每个 Bot 回合仍等满 1 秒、动作全部通过规则校验、整手牌能正常结算并回到大厅。它们不证明客户端像素、操作手感或 AI 强度——强度证据在 §5.1 与 §5.2。

原始产物：`bohrium/doudizhu_m2/runs/ai-basic-03/`（`server.log`、`server.cfg`、`client-a/stdout.txt`、`projection-*.csv`，含 302 张 `-t<tick>-step<n>` 历史快照）与 `bohrium/doudizhu_m2/runs/ai-advanced-01/`（同结构，306 张历史快照）。

## 6. 已知限制

- **没有策略融合**：不同采样世界的候选动作可能不一致，当前按平均价值取一个，未做安全策略或混合策略。
- **采样偏差**：未见牌按剩余张数随机分配，没有为对手的叫分、出牌风格建概率模型；“能压却 Pass 即不可能”是软假设，可能排除合理的留牌世界。
- **playout 简化**：内部策略是启发式而非训练策略，拆牌代价评估不足，深度截断后的估值较粗。
- **叫分无对手模型**：叫分、抢地主、明牌三阶段只用自己手牌强度，不考虑对手可能的手牌分布，两档在这三阶段没有差异。
- **得分口径混合了加倍**：高级档加倍阈值更严格，配对得分差里含加倍决策的影响，不是纯牌力差。
- **样本规模**：每个种子 100 个发牌，置信区间仍较宽；结论只针对当前启发式基线与默认预算。
- **未验证**：128 客户端满载延迟、真实客户端像素与操作手感、与 DouZero/AP-MCTS 的强度对比、跨地图或跨规则变体。

服务端验收的边界另有一条：`sv_ddz_test_input` 产生的输入是合成的按钮点击，不是真人操作；投影证据来自服务端写出的 snapshot 数值，不是客户端截图。

## 7. 日志字段

`bot seated` 记录座位与解析后的档位。`bot action` 在动作成功应用后输出：

```
bot action; seat=%d state=%s think_ticks=%d level=%s type=%s worlds=%d candidates=%d sims=%d depth=%d nodes=%d rejected=%d fallback=%d
```

`worlds` 为实际存活世界数，`rejected` 为被历史过滤掉的世界数，`sims` 为 playout 次数，`depth` 为达到的最大深度，`nodes` 为消耗节点，`fallback=1` 表示回退基础档。搜索回退另有 `bot search fallback` 警告行。动作被规则拒绝时输出 `bot action rejected; seat=%d level=%s error=%s`，并延后一个思考窗口重试。

## 8. 复现

```powershell
C:/Users/z1216/scoop/apps/cmake/current/bin/cmake.exe `
  --build D:/test/ddnet_edge_aim/ddnet_doudizhu/build --target testrunner --parallel 4

$env:DDZ_BENCHMARK_HANDS='100'
./build/testrunner.exe --gtest_also_run_disabled_tests `
  --gtest_filter='DouDizhuBot.DISABLED_AdvancedVsBasicSelfPlayBenchmark'

$env:DDZ_BENCHMARK_SEED='1'
./build/testrunner.exe --gtest_also_run_disabled_tests `
  --gtest_filter='DouDizhuBot.DISABLED_AdvancedVsBasicSelfPlayBenchmark'
```

`DDZ_BENCHMARK_HANDS` 是发牌数，一次运行会打 3 倍的手数。`DDZ_BENCHMARK_WORLDS` 与 `DDZ_BENCHMARK_NODES` 可覆盖搜索预算。原始输出见 `bohrium/doudizhu_ai/selfplay-300hands.txt` 与 `selfplay-seed1.txt`。

服务端双档验收配置为 `bohrium/doudizhu_ai/server_ai_basic.cfg` 与 `server_ai_advanced.cfg`，两者只差档位与日志名。跑法与统计：

```powershell
cd D:/test/ddnet_edge_aim/ddnet_doudizhu
pwsh -File tools/doudizhu/run_flow_probe.ps1 `
  -BaseConfig bohrium/doudizhu_ai/server_ai_basic.cfg `
  -ClientCount 1 -RunSeconds 120 -RunName ai-basic-03

pwsh -File tools/doudizhu/run_flow_probe.ps1 `
  -BaseConfig bohrium/doudizhu_ai/server_ai_advanced.cfg `
  -ClientCount 1 -RunSeconds 120 -RunName ai-advanced-01

python tools/doudizhu/summarize_bot_actions.py bohrium/doudizhu_m2/runs/ai-advanced-01/server.log
```

探针把产物写到 `bohrium/doudizhu_m2/runs/<RunName>/`（`server.log`、`server.cfg`、`client-a/stdout.txt`、`projection-*.csv`），末尾自动跑 `check_projection.py --stage auto`。`summarize_bot_actions.py` 只读日志，按档位、状态、搜索量汇总。检查器自身的单元测试为 `python tools/doudizhu/test_check_projection.py`，全部 fixture 为合成数据，只验证规则本身。
