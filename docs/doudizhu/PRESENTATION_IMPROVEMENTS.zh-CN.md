# 斗地主呈现层改造：空名称、倒计时、提示、动画、中央出牌与 AI 控制

> **历史文档，不是当前行为说明。** 当前三区域版本（资源加载房 → 大厅 → 正桌，76 项资源清单，`LOAD`/`JOIN`/`SPECTATE`/`LEAVE`）的验收口径见 [M2_ACCEPTANCE.zh-CN.md](M2_ACCEPTANCE.zh-CN.md)。本文正文保留为第二轮至第五轮的改造记录，其中的 73 项皮肤、`SKINS`/`EXIT` 按钮、快照名称全部清空、`CVisualId::COUNT = 112`、`TABLE_CENTER_Y = -20`、旧地图 SHA256 与 556 quad 等事实均已被后续改动取代，不得作为当前版本的依据。
>
> 状态：服务端实现、单元测试和单人链路证据已完成；**客户端像素级验收未在本环境执行**，原因与执行方式见第 10 节。
> 工作树 `doudizhu-master`，跟踪 `origin/master` 的 `a5bc19b55ce06fb1192b537b14dfe9f3c9390982`，其上叠加未提交的服务端改动。
> 本文覆盖五轮改造。第五轮（同日）：新增资源准备房间（`sv_ddz_resource_room`），玩家先进大厅、点 `SKINS` 查看 73 项皮肤网格、点 `JOIN` 入座或 `EXIT` 回大厅，逐观察者快照且不改真实 id。第四轮两项：修掉第二局一个真人加两个 AI 按 Ready 却不开局；给专属地图加上背景 quad 装饰（地板、墙面、牌桌、座垫、筹码）。
> 五轮都只改服务端、`tools/` 与 `data/maps/`。`src/game/client`、`src/engine/client`、`datasrc/network.py` 的 `git diff` 为空，未新增 net object。

## 1. 这轮解决的是什么

用户截图暴露了四类遮挡与缺失：牌面 Tee 的锤子压在牌上、名称文字与牌面重叠、`Play`/`Pass` 按钮被武器盖住、出牌没有任何过渡，且只能一张一张点牌。历史改造按以下对应关系处理；最后一行为第三轮追加：

| 问题 | 处理 |
| --- | --- |
| 名称遮挡牌面 | 快照里的显示名全部清空，牌面只靠 skin 识别 |
| 锤子遮挡牌面 | 快照写入 `m_Weapon = -1`，客户端不画武器 |
| 按钮被遮挡且无文字 | 每个按钮一套带文字的皮肤 `ddz1_button_<label>` |
| 不知道要按什么 | 只在轮到自己时出现的提示 Tee，文本 `SPACE / CLICK` |
| 不知道还剩多少时间 | 用 freeze 倒计时条画剩余时间 |
| 出牌没有过渡 | 出牌从出牌者座位滑到中央行，12 tick |
| 发牌没有过程 | 洗牌 + 逐张发牌的动画，`m_DealTicks` 由 20 提到 75 |
| 只能逐张点牌 | 左键按住滑动可连续选牌，同一张牌一次拖动只翻转一次 |
| 人数上限 | `sv_max_clients 128`，虚拟图元 id 逐观察者分配 |
| 出牌堆在出牌者一侧 | 终点只由本次张数决定，在 `TABLE_CENTER_Y = -20` 居中 |
| bot 瞬间出手 | `CBotThinkGate` 强制 50 tick（1 秒）思考 |
| 不能选择对手是否由 AI 控制 | LOBBY 对手头顶 `AI` / `HUMAN` 开关 |
| 手牌离角色太近 | 手牌 `HAND_Y` 200、按钮 `BUTTON_Y` 90、提示 `HINT_Y` 90 |
| 第二局按 Ready 不开局 | 两条回大厅路径只清真人 ready，bot 座位跨手保持 ready |
| 地图空旷、没有牌桌 | 背景 quad 层绘制房间、牌桌、座垫与筹码，556 个 quad |

## 2. 空名称：为什么不是隐藏名板

隐藏名板有两条路，都不成立：

- 改客户端配置 `cl_nameplates`：这是**玩家自己的**设置，服务端无法为某个游戏类型单独设置，而且用户仍会看到别人开着名板。
- 改客户端代码跳过名板绘制：本轮约束是只改服务端，`src/game/client` 不得修改。

因此采用服务端能做的唯一一条：把快照里的名称写成空串。`CPlayer::Snap` 使用缓存的 `m_ClientInfo`，直接改会污染其他游戏类型，所以改为在 `snap` 前复制一份、对副本调用 `ModifyClientInfoSnapshot` 再发送（`src/game/server/player.cpp`）。虚拟图元的名称在 `Snap` 循环里直接写空。

代价与配套：

- 座位字母、bot 标记 `~`、地主标记 `*`、手牌数都不再出现在屏幕上。这是清空名称的直接后果；座位身份仍可从快照的 `m_Seat` 与投影槽位读出，供调试用。
- 按钮的逻辑标签 `m_apButtonNames` 不受影响，仍是动作分派的唯一依据；显示改由皮肤承担，见第 3 节。
- 演示录制仍保留真实名称：`ModifyClientInfoSnapshot` 在 `SnappingClient < 0` 时不动名称，否则回放会失去可读性。

### 2.1 名称重发循环的处理

客户端每个网络 tick 比较自己收到的名称与本地 `PlayerName()`，不一致就以 `GameTickSpeed` 为周期重发（`src/game/client/gameclient.cpp` 的 `m_aCheckInfo` 比较与 `SendInfo`）。名称被清空后这个比较永远不相等，客户端会每秒重发一次。

服务端无法阻止客户端重发，但可以不做无意义的重建：`CGameContext::OnClientInfoChange` 在控制器声明 `HidesClientNames()` 时直接返回，不调用 `InvalidateClientInfo()`。存储的名称、部落、皮肤都没变，被跳过的只是"把同一份隐藏名称再算一次"。该钩子默认返回 `false`，其他游戏类型行为不变。

**未解决的部分要说清楚**：每秒一次的上行 `ChangeInfo` 消息仍然存在，每条几十字节，对单人桌可忽略。若将来要彻底消除，需要在协议层面让客户端知道名称被隐藏，这超出本轮"只改服务端、不加 net object"的约束。

## 3. 按钮：皮肤承担文字

按钮的列间距 96 与命中半径 42 不变，纵向位置随整体下移从 `BUTTON_Y = 40` 提到 `90`（第 12 节给出全部参数）。变化只有两处：

- 皮肤改为 `ddz1_button_<label>`，标签小写，如 `ddz1_button_play`、`ddz1_button_nobid`。
- `tools/doudizhu/generate_assets.py` 的 `draw_button(label)` 把文字画进牌体区域，字号按标签长度在 46 与 38 之间选择；原有空框 `ddz1_button.png` 保留，避免旧引用找不到文件。

已生成 17 个：`ready`、`bid1`、`bid2`、`bid3`、`nobid`、`rob`、`norob`、`show`、`noshow`、`double`、`play`、`pass`，第三轮追加 `ai`、`human` 两个座位开关标签，第五轮追加资源房间的 `skins`、`join`、`exit`。生成命令：

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu
python tools\doudizhu\generate_assets.py --out build-client\data\skins --all
```

实测输出 `generated 73 skin files`，其中 54 张牌面（52 张花色牌加 `ddz1_jb`、`ddz1_jr`）、1 张牌背、1 个空框按钮、17 个带字按钮。

## 4. 倒计时：freeze 条怎么被复用

### 4.1 客户端条件

`CFreezeBars::RenderFreezeBar` 要求 `m_FreezeEnd > 0`、`m_FreezeStart != 0`、`m_FreezeEnd > m_FreezeStart`、`m_HasExtendedDisplayInfo`，且进度按

$$\text{Progress} = \frac{\operatorname{clamp}(\text{Max} - (\text{Tick} - \text{FreezeStart}), 0, \text{Max})}{\text{Max}}, \quad \text{Max} = \text{FreezeEnd} - \text{FreezeStart}$$

计算。`m_HasExtendedDisplayInfo` 只要求 `m_JumpedTotal != -1`，斗地主固定写 0 即满足。

**由此得到一条硬约束**：`FreezeStart` 不能在每帧被设成"当前时间"。那样 `Max` 会与剩余时间同步缩短，`Progress` 恒接近 1，条不动。窗口必须固定在阶段起点。

### 4.2 服务端换算

`CTableSession` 记录阶段窗口 `m_StateStartTick` / `m_StateDuration`，并提供 `StateStartTick()` / `StateDurationTicks()`。控制器换算成服务器 tick：

```text
FreezeEnd   = Server()->Tick() + DeadlineTicks()
FreezeStart = FreezeEnd - StateDurationTicks()
```

起点可能为 0（例如阶段性开始于服务器 tick 0），而客户端要求非 0，因此整体平移使 `FreezeStart >= 1`；两端同时平移，`Max` 不变，进度公式不受影响。`-1` 是 deep freeze，不使用。

窗口只写给 `ActingSeat()` 对应的座位，其余座位与其余对象一律为 0。

### 4.3 `RestartDeadline` 与同阶段续期

PLAYING 里每一手牌都会重开期限，但阶段本身不变。原先的实现直接写 `m_Deadline = Tick + PlayTicks`，绕过了阶段起点，倒计时条从第二手起就失效。现在所有续期都走 `CTableSession::RestartDeadline(Ticks)`，它同时写 `m_Deadline`、`m_StateStartTick`、`m_StateDuration`；`EnterState` 内部也调用它。改动覆盖 `AdvanceBidding`、`AdvanceRobbing`、`ApplyPlay`、`ApplyPass` 与 delegate 失败分支。

### 4.4 冻结外观的两项副作用

- `m_FreezeEnd != 0` 会让客户端加 `TEE_EFFECT_FROZEN | TEE_NO_WEAPON`，即倒计时期间该 Tee 有雪花粒子。**这是用户已确认接受的副作用**，同时也顺带保证倒计时期间不画武器。
- 同一路径会触发"冻结换皮"：`players.cpp` 在 `Frozen && !m_NoSkinChangeForFrozen` 时把皮肤换成 ninja。若不处理，行动者的牌面或头像会在倒计时期间变成忍者，倒计时与可读性互相破坏。

因此新增 `IGameController::GameInfoFlags2()` 钩子（默认返回 0），`IGameController::Snap` 把返回值 OR 进 `GameInfoEx.m_Flags2`；斗地主返回 `GAMEINFOFLAG2_NO_SKIN_CHANGE_FOR_FROZEN`。这是本轮唯一改动 `GameInfoEx` 的地方，其他游戏类型的 `m_Flags2` 逐位不变。

自身真实角色不走虚拟图元路径，由 `CCharacter::Snap` 与 `CCharacter::SnapCharacter` 里的 `ModifyCharacterSnapshot` 钩子写同一组值：

```text
m_Weapon     = -1
m_FreezeStart / m_FreezeEnd  = 该座位的窗口
m_JumpedTotal = 0
```

钩子只改快照，不改 `m_Core` 与 `m_FreezeTime`，角色不会真的被冻结。

## 5. 提示 Tee

`EVisualRole::HINT` 是唯一带可读名称的对象。

- 位置 `HINT_X = 300`、`HINT_Y = 90`，即按钮水平线最右侧，距原点 $\sqrt{300^2+90^2} \approx 313$，小于客户端瞄准上限 360；与最近手牌中心的纵向差 110 单位，大于 `HAND_HIT_RADIUS + BUTTON_HIT_RADIUS`；与中央桌面行 `TABLE_CENTER_Y = -20` 相差 110 单位。
- 文本 `SPACE / CLICK`，12 字节，在 16 字节的协议名称字段内。
- 只在 `m_ViewerActs` 为真时出现，即观察者本人是当前应行动座位；观众永远不会看到它。
- 不参与命中测试，因此即使落在瞄准半径内也不会抢走点击。
- 皮肤 `default`、武器 -1、`FreezeStart/End` 均为 0，不会被误认为牌面或倒计时。

## 6. 动画

### 6.1 出牌

`CTableSession` 记录 `m_LastPlayTick`，在 `ApplyPlay` 成功时写入 `m_Tick`；`ResetHandState`、`ApplyPass` 的回合清空、`StartPlaying` 同步置 -1。投影按

$$t = \operatorname{clamp}\left(\frac{\text{SessionTick} - \text{LastPlayTick}}{12}, 0, 1\right)$$

在出牌者相对座位与中央行之间做线性插值。id 使用固定的 `CVisualId::PlayedCard(i)` 槽位，跨快照不变，客户端才能插值而不是瞬移。

**终点与座位无关**。第三轮把 `CLayout::TableCardOffset` 的签名由 `(int RelativeSeat, int Index, float*, float*)` 改为 `(int Index, int Count, float*, float*)`，实现只读本次出牌张数：

```text
Shown  = max(1, Count)
StartX = -TABLE_CARD_STEP_X * (Shown - 1) * 0.5
*pX    = StartX + TABLE_CARD_STEP_X * Index
*pY    = TABLE_CENTER_Y
```

因此 1 张、5 张、20 张都在 `TABLE_CENTER_Y = -20` 这一行上按实际张数居中，出牌者是谁只影响插值起点、不影响终点。旧实现用 `TABLE_SELF_Y` / `TABLE_OTHER_Y` 把牌贴在出牌者一侧，屏幕左侧因此堆牌；这两个常量已删除。

只显示最近一手牌这一点原本就成立：`BuildProjection` 只遍历 `m_LastPlayCards`，`ApplyPass` 两连过时清空 `m_LastPlay`。本轮不引入历史列表。

### 6.2 洗牌与发牌

`CConfig::m_DealTicks` 由 20 提到 75（1.5 秒）。`DealCardPosition` 是一个纯函数，输入 `(Index, ElapsedTicks, FinalX, FinalY)`：

- 前 25 tick 洗牌：5 张牌背在 `DEAL_ORIGIN` 附近按 `cos/sin` 小幅往复，读作一叠在洗的牌。
- 之后逐张：第 `i` 张在 `25 + 2i` tick 起飞，用 10 tick 从中心飞到最终位置。

**隐私**：整个 DEALING 阶段只发 `CARD_BACK` 与皮肤 `ddz1_back`，不调 `FormatCard`、不调 `FormatSkinName`。因此动画期间既看不到自己的牌，也看不到别人的牌；皮肤名本身就能识别一张牌，所以这一条不能只做到"不发名称"。

牌背数量上限由 5 提到 20（`MAX_OPPONENT_BACKS = MAX_HAND_CARDS`），并以两行十列排布（`OpponentBackOffset`），否则 20 张会排成比屏幕更宽的一行。

### 6.3 AI 思考一秒

第三轮之前，`DriveBotSeat` 在轮到 bot 的下一帧就出手，观感上是瞬间翻牌。现在每次出手前必须等满 50 tick（`sv_tick_speed` 默认 50，即 1 秒）。

门控抽成纯头文件类 `doudizhu::CBotThinkGate`（`src/game/server/doudizhu/bot.h`），不依赖控制器状态，可单独单测：

- `static constexpr int THINK_TICKS = 50;`
- 窗口键是 `(Seat, State, StateStartTick)`。只有三者都相同时才继续用旧窗口；任一变化就记 `m_StartTick = SessionTick` 并返回 false。
- `Ready()` 在 `SessionTick - m_StartTick >= THINK_TICKS` 时放行；`Remaining()` 供调试；`Reset()` 清空。

`StateStartTick` 必须入键：同一座位连续两手牌之间 `State` 可能都是 PLAYING，只有回合续期会通过 `RestartDeadline` 刷新阶段起点，不带这个字段就无法区分两手牌，第二手起会失去等待。

控制器侧：非 bot 座位先 `Reset()` 再返回；未到时间直接返回；`ApplyPlay` 失败时记 `m_BotRetryTick = TickCount() + THINK_TICKS` 退避，成功则 `Reset()`。LOBBY 分支不等待，因为 `SetBot` 已把座位置为 Ready，再等一秒只会拖慢开局。成功日志带等待量，可直接核对：

```text
bot action; seat=%d state=%s think_ticks=%d
```

实测（`bohrium/doudizhu_m1/server-solo.log`，120 秒单人局）：39 条 `bot action`，其中 **39 条 `think_ticks=50`**，无其他取值；`bot action rejected` 0 条。

### 6.4 对手座位的 AI 开关

LOBBY 阶段每个**没有真实客户端**的对手头顶多一个按钮，皮肤随当前状态取 `ddz1_button_ai` 或 `ddz1_button_human`，点击在"bot 占用"与"空位"之间切换。

- 槽位：`CVisualId` 新增 `SEAT_TOGGLES = MAX_SEATS - 1 = 3`，位于 `HINTS` 与 `AVATARS` 之间；`SeatToggle(RelativeSeat)` 取该段内第 `RelativeSeat - 1` 格。
- 角色复用 `BUTTON`，用 `m_Seat >= 0` 与阶段按钮（`m_Seat == -1`）区分，既有按钮断言不受影响；`m_CardIndex = RelativeSeat - 1`，命中后能直接换回权威座位。
- 位置：头像坐标再上移 `SEAT_TOGGLE_OFFSET_Y = -56`，即座椅上方；与原点距离 $\sqrt{160^2+316^2} \approx 354$，仍在 360 瞄准半径内。
- 显隐：只对 `ViewerSeat >= 0`、`State() == LOBBY`、且 `ClientInSeat(Other) < 0` 的座位生成。真人入座后按钮自动消失，观众也看不到。
- 命中：`HitTestSeatToggle` 遍历 `RelativeSeat = 1..SeatCount-1`，用与阶段按钮相同的 `BUTTON_HIT_RADIUS`，返回权威座位或 -1。`HandleDirectInput` 的按下沿先试它，再试阶段按钮，最后才进入拖动，三者互不抢点击。
- 生效：`ToggleSeatBot` 调 `SetBot`，同步 `m_aBotChoice[Seat]`（1 显式开、0 显式关、-1 未表态），清空该座位朝向与选牌、重置思考门控，并写日志 `bot toggle; seat=%d bot=%d client_id=%d state=%s`。
- **不被立刻填回**：`FillBots` 在 `sv_ddz_bots = 1` 下逐帧补位，原本会把刚关掉的座位重新填成 bot。现在它在 `m_aBotChoice[Seat] == 0` 时直接跳过。真人入座顶掉 bot、或真人断线释放座位时，该选择重置为 -1，补位重新生效。该条由代码路径核对确认，`src/test/doudizhu_presentation_test.cpp` 不含 `FillBots` 或 `m_aBotChoice` 断言；点击开关本身的实际效果需在用户桌面观察 `bot toggle` 日志与画面。

### 6.5 全桌就绪就必须开局

第四轮修复的一个卡死：**AI → HUMAN → 按 Ready → 再切回 AI**，桌面看起来已经三座齐备，却永远停在 LOBBY。

原因在开局触发点单一。`CTableSession::Ready()`（`session.cpp`）在设置 `m_Ready` 的那个调用里检查全桌，全部就绪才调 `StartHand`；而 `SetBot(Seat, true)` 会直接把座位标为 `m_Connected = true, m_Ready = true`（`session.cpp:212-234`），这条路径不经过 `Ready()`。于是：座位先被切开成空位，玩家按 Ready 时因为有空位而不开局（正确）；座位再变回 bot 后，全桌条件已满足，却再没有任何代码去开局——`DriveBotSeat` 的 LOBBY 分支是空操作，`FillBots` 只负责填座。

修法是把"检查全桌并开局"从 `Ready()` 里抽出来，变成可以反复轮询的 `CTableSession::TryStartFullTable()`（public）：仅 LOBBY、且每个座位 `SeatOccupied && m_Ready` 时才 `StartHand`，否则返回 false 且不写错误（未满座是正常状态）。控制器在 `Tick()` 里于 `FillBots()` 之后调一次 `StartHandWhenLobbyReady()`，成功时写 `lobby auto start; seat_count=%d`。`Ready()` 自身行为不变。

回归测试 `DouDizhuSession.RetoggledBotStartsWithoutSecondReady` 完整复现这条序列：机器人→人（座位变空）→`Ready(0)` 仍停 LOBBY、`TryStartFullTable` 返回 false→人→机器人（座位完整且就绪）→`TryStartFullTable` 返回 true 且进入 DEALING。

### 6.6 第二局一个真人按 Ready 也不开局

第四轮第二个卡死：**第一局结束后，场上剩一个真人与两个 AI，真人按 Ready 却不开局**；把某个 AI 切成 human 再切回 AI 就能开始。

根因在回大厅时把 bot 的 ready 一并清掉。`EndHandToLobby()` 原本对每个座位写 `m_Ready = false`，而这条状态没有任何代码会恢复：`SetBot(Seat, true)` 只在**切换**时置 ready（`session.cpp:212-234`），`FillBots()` 对已经是 bot 的座位直接 `continue`，`DriveBotSeat()` 的 LOBBY 分支是空操作（注释即写明座位由 `SetBot` 标为 ready）。于是第二局的全桌条件永远不满足，`TryStartFullTable()` 每帧返回 false；切 human 再切 AI 之所以能开局，是因为 `ToggleSeatBot → SetBot(seat, true)` 重新写了 ready。

修法只有一行，语义是「只有真人需要重新按 Ready」：

```cpp
m_aSeats[Seat].m_Ready = m_aSeats[Seat].m_Bot;
```

同一条失效机制还存在于另一条回大厅路径 `ResetToLobby()`（连续无人叫地主超过 `MAX_REDEALS = 16` 次后的重开兜底，`session.cpp:463`），一并改为相同写法。控制器 `OnReset()` 则相反：重置地图时必须把 session 里的 bot 座位交还为空位（`m_Session.SetBot(Seat, false)`），否则旧 bot 会带着 ready 跨地图残留；`FillBots()` 会在需要时重新补位。

回归测试 `DouDizhuSession.SecondHandStartsWithBotsWithoutRetoggling` 显式走完一手牌：座位 0 真人 + 座位 1/2 bot → `Ready(0)` 进入 DEALING → 显式叫三分并过掉抢地主（不能靠委派路径，`Delegate()` 在 BIDDING 固定 `Bid(Seat, 0)`，会让会话撞上重发上限而从 `ResetToLobby()` 回大厅，测不到本 bug 的路径）→ 委派打到有人出完 → 断言 `Seat(0).m_Ready == false`、`Seat(1)/Seat(2).m_Ready == true` → 再 `Ready(0)` 必须进入 DEALING 且总牌数为 54。

## 7. 虚拟图元 id 与 128 人

### 7.1 为什么不能再用固定 id

旧实现把图元 id 固定为 `5 + 槽位`，并 `static_assert(LIMIT <= LEGACY_MAX_CLIENTS)`，即 64。已有提示、20 张背牌、动画时总槽位为 89；第三轮再添 3 个座位开关后为 **112**。两者都超过 64，且 128 客户端本可以寻址更多 id。

改为**逻辑槽位 + 逐观察者映射**：

- `CVisualId` 只定义槽位号（`OwnCard`、`PlayedCard`、`Button`、`Hint`、`SeatToggle`、`Avatar`、`OpponentBack`），`COUNT = 20 + 20 + 4 + 1 + 3 + 4 + 60 = 112`，由 `static_assert(COUNT <= MAX_CLIENTS)` 守住。`SEAT_TOGGLES = MAX_SEATS - 1 = 3` 排在 `HINTS` 与 `AVATARS` 之间，因此头像与背牌基址已随之平移。
- `BuildVisualIdMap(pClientOccupied, ViewerClientId, pOutMap)` 从 `[0, MAX_CLIENTS)` 顺序取空闲 id，跳过所有真实在线客户端 id 与观察者自己的 id。结果只取决于占用集合，因此在观察者集合不变时逐帧稳定，客户端的插值不会被打断。
- 占满时尾部留 -1，`BuildProjection` 跳过这些槽位。槽位顺序把交互对象放在前面，所以先失去的是对手背牌，不是手牌或按钮。

`Snap` 里所有虚拟图元写 `Character.m_Weapon = -1`；`ClientInfo` 只有 HINT 保留名称。

### 7.2 128 连接与旧客户端

- `SERVERINFO_MAX_CLIENTS` / `MAX_CLIENTS` 为 128，`GetMaxClients` 对 DDNet ≥ 19000 返回 128，对 16/64 上限的旧客户端分别返回更小的值。
- `OnPlayerConnect` 检查 `ClientSupportsServerMaxClients`：不满足则放入 `TEAM_SPECTATORS` 并提示"需要支持 128 玩家的 DDNet 客户端"，不占座。
- `Snap` 开头再检查一次并直接返回：一次性判断挡不住重连与旧版本切换，而向 16/64 上限客户端发送 ≥64 的 id 会被它当成其他玩家，画面会错乱。
- `server_solo.cfg` 与 `server_ddz.cfg` 均改为 `sv_max_clients 128`、`sv_max_clients_per_ip 8`。

## 8. 拖动选牌

状态是每客户端一份，共三个数组：`m_aFireHeld`、`m_aDragging`、`m_aDragVisited[MAX_CLIENTS][MAX_HAND_CARDS]`。

判定依据：客户端按住时把 `m_Fire` 的最低位置 1 并逐帧自增（`src/game/client/components/controls.cpp`），因此 `m_Fire & 1` 是"按住"，计数变化是"按下沿"。

```text
按下沿：先 HitTestSeatToggle；命中 → ToggleSeatBot 并 EndDrag，不进入拖动
        否则 TryPressButton；命中 → EndDrag，不进入拖动
        均未命中 → 开始拖动，命中手牌则翻转并标记 visited
按住且拖动中：命中未访问过的手牌才翻转
松开：EndDrag
```

同一张牌在一次拖动里只翻转一次，因此来回滑动不会反复切换。清理时机：UI 获得焦点（菜单、聊天、计分板）、松开按键、阶段变化、行动座位变化、断线、`OnReset`。清理时同时清空 `m_aLastInput`，避免下一帧被当成新的按下沿。

按钮与座位开关优先且不进入拖动，保证"点按钮"和"滑过按钮区"不会互相干扰。

## 9. 已运行的验证

| 项目 | 命令 | 结果 |
| --- | --- | --- |
| 构建 | `cmake --build build --target game-server testrunner --parallel 4` | 成功，无 error |
| 单元测试 | `testrunner --gtest_filter='*DouDizhu*'` | **80 / 80 通过**（4 个测试套件：Session 25、Cards 4、Rules 10、Presentation 41） |
| 资源生成 | `generate_assets.py --out build-client\data\skins --all` | `generated 73 skin files`，含 17 个 `ddz1_button_<label>`（本轮追加 `skins`、`join`、`exit`） |
| 单人链路 | `solo_input_probe.ps1 -RunSeconds 120` | `seat assigned 1`、`bot seated 2`、`bot action 39`、`bot rejected 0`、`input step 69`、`input confirm 15`、`resume dropped 0`、`rejected 0`、`unplayable 0`、`invalid header 0`、`failed to load 0`；39 条 `bot action` 全部为 `think_ticks=50` |
| 单人链路（第四轮后） | `solo_input_probe.ps1 -RunSeconds 90` | `seat assigned 1`、`bot seated 2`、`bot action 24`、`bot rejected 0`、`input step 38`、`input confirm 8`、`resume dropped 0`、`rejected 0`、`unplayable 0`、`invalid header 0`、`failed to load 0`；24 条 `bot action` 全部 `think_ticks=50`，`lobby auto start` 0 条 |
| 单人链路（资源房间后） | `solo_input_probe.ps1 -RunSeconds 90`（`sv_ddz_resource_room 0`） | `seat assigned 1`、`bot seated 2`、`bot action 27`、`bot rejected 0`、`input step 49`、`input confirm 10`、`resume dropped 0`、`rejected 0`、`unplayable 0`、`invalid header 0`、`failed to load 0`；27 条 `bot action` 全部 `think_ticks=50` |
| 地图生成 | `python tools/doudizhu/make_map.py --out data/maps/doudizhu.map` | `12328` 字节、`556` 个 quad、`84512` 字节 quad 数据；`map check` 全部断言通过 |
| 地图结构 | 生成器自检 | 2 个 group（背景 quad 层 + game tile 层）、2 个 data blob、quad 层 `m_Image = -1`、`m_Version = 2`，逐 quad 校验 envelope、texcoords 与中心 |
| 客户端边界 | `git diff -- src/game/client src/engine/client datasrc/network.py` | 空 |

所有 4 个套件共 **80 项**。本轮（资源房间）新增 7 项：`ResourceManifestCoversEveryTableSkin`（73 项清单唯一、`ddz1_` 前缀、`MAX_SKIN_LENGTH` 上限、名字与下标正反向一致、整副牌都在前 54 项内、越界与 nullptr 安全）、`ResourceButtonsCarryTheirLabels`（17 个带字按钮的标签与下标对应，`skins` = 70、`join` = 71、`exit` = 72，牌面/牌背/空框无标签）、`ResourceSlotsAreUniqueAndLeaveTheRoomButtonsFree`（0–72 槽位唯一且不占用 `Button(2)`/`Button(3)`，越界返回 -1）、`ResourceProjectionListsEverySkinAndBothButtons`（73 个 `RESOURCE_SKIN` 加 2 个 `BUTTON`、id 两两不同且都在 `[0, MAX_CLIENTS)`、每项字段逐一核对、`BuildProjection` 不输出 `RESOURCE_SKIN`）、`ResourceGridClearsTheLocalTeeAndTheButtonRow`（73 个中心点唯一、行列符合常量、网格最低行与按钮行都不与本地 Tee 相交）、`ResourceIdsStayClearOfRealClients`（两个不同 viewer 下资源 id 不取 viewer 或已占用 id，重复构建结果一致）、`ResourceRoomStateIsPerClient`（逐客户端进出、重复进出、单清与全清）。第四轮新增 3 项：`RetoggledBotStartsWithoutSecondReady`（复现 AI→human→Ready→AI 序列并断言能开局）、`TableRowClearsTheLocalTee`（用 64 单位渲染体断言桌面行同时避开对手背牌与本地 Tee）、`SecondHandStartsWithBotsWithoutRetoggling`（显式打完一手牌后验证 bot 座位跨手保持 ready，一个真人按 Ready 即可开第二局）。第三轮新增 7 项：

- `EveryPlayIsCentredOnTheTable`：1 至 20 张的出牌首尾 x 关于 0 对称、`y == TABLE_CENTER_Y`、间距等于 `TABLE_CARD_STEP_X`，与出牌者无关。
- `ProjectedPlayRestsOnTheCentreRow`：三个真人视角加观众，在 `m_SessionTick = LastPlayTick + 12` 后所有 `PLAYED_CARD` 都落在中央行的同一 x 范围。
- `LobbyOffersSeatSwitches`：两个对手各一个开关槽位、皮肤随 `m_aSeatBotChoices` 取 `ai` / `human`、名称为空；观众与禁用状态不生成。
- `SeatSwitchHitTest`：命中返回权威座位，半径外返回 -1，隐藏座位、观众、禁用状态均返回 -1，且不与手牌或阶段按钮重叠。
- `SeatSwitchSlotsAreDisjoint`：`COUNT <= MAX_CLIENTS` 且所有槽位两两不同。
- `WholeLayoutIsInsideTheAimingRadius`：20 张手牌（含选中抬起）、按钮、座位开关、提示全部小于 360，且每张手牌都能被命中。
- `BotThinkGateHoldsEachTurn`：0 与 49 tick 不放行、50 tick 放行；同一座位进入下一手（`StateStartTick` 变化）重新等待；换座位或换阶段重新等待；`Seat == -1` 清空。

上一轮（第二轮）新增的 7 项仍在运行：`VisualIdMapSkipsOccupiedAndViewer`、`VisualIdMapRunsOutGracefully`、`HintAppearsOnlyForActingViewer`、`DealingProjectionHidesCardFaces`、`PlayedCardAnimatesFromSeatToTable`、`AvatarNamesAreEmpty`、`FreezeWindowKeepsItsLength`。

旧版探针那行（`input confirm 1`、`resume dropped 8`、90 秒）是上一轮的结果，当时 `input confirm` 降到 1 是因为发牌拉长到 75 tick 使手数减少。本次 120 秒探针为 `input confirm 15`、`resume dropped 0`，判据仍为 `> 0` 且 `rejected == 0`、`unplayable == 0`，未放宽。

## 10. 未运行的验证

- **客户端像素级验收**。代理进程运行在独立合成桌面 `exebox-*`，不是会话输入桌面 `Default`，`SendInput`、`SetForegroundWindow` 对非输入桌面失败，客户端窗口也拿不到键盘焦点；客户端截图路径在 `WindowActive()` 处提前返回，读不到像素。因此三轮都**没有**任何屏幕截图证据，全部结论都停在服务端僵照与单元测试层面。第三轮新增的中央行、50 tick 思考、座位开关与下移后布局同样只有僵照与日志证据。
- 三客户端逐观察者快照未在第三轮重跑。`bohrium/doudizhu_m1/projection-*.csv` 是旧 `dm1` 地图与 6 张可见手牌布局的产物，**不能作为本轮呈现的证据**。

### 需要在用户桌面执行

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu
pwsh -NoProfile -File bohrium\doudizhu_m1\run-m1.ps1
```

单客户端，`sv_ddz_bots` 补满另外两座。检查以下各项：

1. 报告出现 `client a pid=...`，窗口可见。
2. 进服后先停在大厅（不占座，角色站在原地）。把鼠标移到右侧 `SKINS` 按钮上点一下，看到 15 列×5 行的 73 项皮肤网格；网格下方是 `JOIN` 与 `EXIT` 两个按钮。点 `EXIT` 回到大厅，再点 `JOIN` 入座，两个 bot 座位自动补位。
3. 资源网格只有自己看得到；另开一个客户端进服时，它看到的是大厅与 `SKINS`/`JOIN`，而不是别人的网格。
4. 三个 Tee 上都没有锤子、没有名称文字。
5. 轮到本人时右侧出现提示 Tee，显示 `SPACE / CLICK`。
6. 行动者头像下方出现倒计时条，且随剩余时间缩短。
7. 按钮上有文字，且不被任何武器遮挡。
8. 发牌阶段能看到洗牌与逐张发牌，期间看不到任何牌面。
9. 出牌后牌从出牌者座位滑到屏幕正中，不再偏向左或右；连续几次出牌都落在同一行，并按本次张数左右对称。
10. 按住左键横滑可连续选牌，来回滑动不会反复切换。
11. bot 出手前停顿约 1 秒，不会同时瞬间翻牌。
12. LOBBY 阶段两个对手头顶各有一个带文字按钮（`AI` 或 `HUMAN`）：点一下切到空位后不会立即被补回，再点一下恢复。
13. 自己的手牌整体靠下，两行 20 张都能用鼠标瞄到并点击（不需要拖动镜头）。

## 11. 相关文件

- `src/game/server/gamecontroller.h`：`ModifyCharacterSnapshot`、`ModifyClientInfoSnapshot`、`GameInfoFlags2`、`HidesClientNames` 四个钩子。
- `src/game/server/gamecontroller.cpp`：`GameInfoEx.m_Flags2 |= GameInfoFlags2()`。
- `src/game/server/entities/character.cpp`：两处 `ModifyCharacterSnapshot` 调用点。
- `src/game/server/player.cpp`：`ClientInfo` 副本与 `ModifyClientInfoSnapshot`。
- `src/game/server/gamecontext.cpp`：`OnClientInfoChange` 的 `HidesClientNames()` 短路。
- `src/game/server/doudizhu/presentation.h` / `.cpp`：槽位、映射、布局、动画、提示、座位开关。
- `src/game/server/doudizhu/resources.h` / `.cpp`：73 项皮肤清单、`CResourceRoom` 逐客户端状态、资源投影。
- `src/game/server/doudizhu/bot.h`：`CBotThinkGate`，50 tick 思考门控。
- `src/game/server/doudizhu/session.h` / `.cpp`：`RestartDeadline`、阶段窗口、`m_LastPlayTick`、`m_DealTicks`、`TryStartFullTable`。
- `src/game/server/gamemodes/doudizhu.h` / `.cpp`：钩子实现、`Snap`、拖动状态机、`DriveBotSeat`、`ToggleSeatBot`、`FillBots`、`StartHandWhenLobbyReady`、128 检查、CSV 输出。
- `src/test/doudizhu_presentation_test.cpp`：呈现、映射、思考门控与桌面行避让测试。
- `tools/doudizhu/generate_assets.py`：按钮文字皮肤与牌面皮肤，共 73 个。
- `tools/doudizhu/make_map.py`：生成专属地图与背景 quad 装饰，并自检结构、tile 边界与每个 quad 的字段。
- `tools/doudizhu/check_projection.py`：牌面改按 skin 判定，freeze 断言改为"仅头像可有且窗口可用"。
- `bohrium/doudizhu_m1/server_solo.cfg`、`server_ddz.cfg`：128 人上限。

## 12. 布局参数（第四轮定稿）

`CLayout` 当前值。单位与世界坐标一致，原点为本地角色位置，y 轴向下。

| 常量 | 值 | 说明 |
| --- | --- | --- |
| `OWN_X` / `OWN_Y` | 0 / 0 | 本地 Tee 由相机锁在屏幕中心，世界坐标下移无效 |
| `OTHER_LEFT_X` / `OTHER_RIGHT_X` | -160 / 160 | 两个对手的横向位置，第四轮从 ±220 收窄 |
| `OTHER_Y` | -260 | 对手纵向位置，第四轮从 -165 上移 95 |
| `HAND_FIRST_X` | -162 | `-(10-1) × 36 × 0.5`，两行共用列位 |
| `HAND_Y` | 200 | 首行中心 |
| `HAND_ROW_STEP_Y` | 56 | 两行间距 |
| `HAND_SELECTED_LIFT` | 26 | 选中牌上提量 |
| `HAND_HIT_RADIUS` | 22 | 小于列距 36，命中取最近者 |
| `BUTTON_Y` | 90 | 阶段按钮行，与首行手牌相距 110，大于 64 |
| `BUTTON_SPACING` / `BUTTON_HIT_RADIUS` | 96 / 42 | 列距与命中半径 |
| `TABLE_CENTER_Y` | -100 | 所有出牌的中央行，第四轮从 -20 上移 80 |
| `TABLE_CARD_STEP_X` | 34 | 桌面牌列距 |
| `SEAT_TOGGLE_OFFSET_Y` | -56 | 头像上方偏移（y 再减 56） |
| `HINT_X` / `HINT_Y` | 300 / 90 | 提示 Tee，距原点约 313 |
| `DEAL_ORIGIN_X` / `DEAL_ORIGIN_Y` | 0 / -100 | 洗牌堆与发牌起点，跟随桌面行 |
| `RESOURCE_COLUMNS` | 15 | 资源网格列数，73 项排成 5 行 |
| `RESOURCE_STEP_X` / `RESOURCE_STEP_Y` | 58 / 58 | 资源网格行列距（单元格 64 单位渲染体留 6 单位缝隙） |
| `RESOURCE_FIRST_X` | -406 | 首列 x = $-(15-1)\times58/2$ |
| `RESOURCE_FIRST_Y` | -330 | 首行 y；最低行中心 -90，覆盖 [-122, -58] |

可点击性核算（客户端瞄准上限 360）：

- 手牌第二行最远点 $\sqrt{162^2 + 256^2} \approx 303$，选中抬起后更近。
- 按钮行：`ButtonOffset` 以 `Center = (3-1)×0.5 = 1` 居中，四个槽位的 x 为 -96、0、96、192；最右一个加命中半径 42 也只有 234。
- 座位开关 $\sqrt{160^2 + 316^2} \approx 354$。
- 对手头像 $\sqrt{160^2 + 260^2} \approx 305$。
- 桌面行 20 张时最远点 $\sqrt{323^2 + 100^2} \approx 338$。
- 提示 Tee $\sqrt{300^2 + 90^2} \approx 313$。

以上均小于 360，所以默认 `cl_mouse_max_distance 400` 下无需调高即可点到每一个可交互对象。

### 12.1 桌面行为什么必须落在 -122 与 -64 之间

第四轮把桌面行上移的约束不是审美，而是两个渲染体之间的夹缝。客户端渲染 Tee 与卡牌用的都是 64 单位见方的四边形：`CRenderTools::GetRenderTeeAnimScaleAndBaseSize` 返回 `BaseSize = pInfo->m_Size`，随后 `IGraphics::CQuadItem BodyItem(BodyPos.x, BodyPos.y, BaseSize, BaseSize)`（`src/game/client/render.cpp`）；卡牌皮肤是 512×256 图集里 3×3 格、192 单位的体，按格子比例渲染后同样是 64 单位高。因此：

- 本地 Tee 锁在原点，占 $y \in [-32, 32]$。
- 要盖住桌面牌，牌的上边必须低于 Tee 的头顶：$y - 32 > -32$，即 $y > 0$ 不成立——牌只要在 Tee 上方就必然与 Tee 不相交，真正要避开的是**下边**：$y + 32 < 32$ 恒成立，所以牌必须整个落在 Tee 上方，即 $y + 32 < -32 \Rightarrow y < -64$。
- 对手背牌两行居中排在头像下方：第二行中心 $OTHER_Y + 40 + 34 = -186$，下边 $-154$。牌的上边必须高于它：$y - 32 > -154 \Rightarrow y > -122$。

合起来是 $-122 < y < -64$，取中点得 `TABLE_CENTER_Y = -100`：上边 -132（距背牌下边 22 单位），下边 -68（距 Tee 头顶 36 单位）。发牌堆 `DEAL_ORIGIN_Y` 跟随同一行，否则洗牌会在玩家身上。单元测试 `TableRowClearsTheLocalTee` 把这两个不等式写成断言。

### 12.2 对手背牌为何不需要收窄

`OpponentBackOffset` 按**行内张数**居中（`InThisRow = min(10, Count - Row*10)`），20 张时两行各 10 张，最右中心 $160 + 9 \times 30 / 2 = 295$，加渲染半宽 32 得右缘 327。可视区由 `IGraphics::CalcScreenParams`（`src/engine/graphics.cpp:4-29`）给出：16:9、zoom 1 时高度约 716、宽度约 1273，可视半宽约 636、半高约 358。327 与最高点座位开关 -316 都在界内，且背牌不参与命中测试，因此不改间距。

**本地 Tee 自身不下移**：客户端把相机锁在预测本地角色上（`cl_dyncam 0`，`CCameraInfo::Reset` 把 zoom 设为 1、deadzone 设为 0），世界坐标里的 y 偏移只会改变观众看到的相对位置，不会让屏幕上的自己向下移；因此移动的是手牌、按钮、提示、对手与桌面行，不是角色。

## 13. 地图装饰（第四轮）

### 13.1 为什么装饰只能放在 game 层之前

`CMapRenderer::OnInit` 按组与层的顺序遍历，并维护一个 `PassedGameLayer` 标志（`src/game/map/map_renderer.cpp:48-63`）：`RENDERTYPE_BACKGROUND` 一旦遇到带 `TILESLAYERFLAG_GAME` 的层就 `return`，`RENDERTYPE_FOREGROUND` 在遇到它之前 `continue`。换句话讲，**放在 game 层之后的 quad 在 in-game 渲染里根本不会被画**，而地图加载不会报任何错。

因此地图改为两个组：

| 组 | 层 | 内容 | data blob |
| --- | --- | --- | --- |
| 0 | 0 | 背景 quad 层，`m_Image = -1` 纯色 | 1 |
| 1 | 1 | 原 game tile 层，100×100 全 AIR 加 SOLID 边框 | 0 |

两组 `m_OffsetX/Y` 与 `m_ParallaxX/Y` 全是 0。视差为 0 时 `CRenderLayerGroup::Render`（`src/game/map/render_layer.cpp:286-292`）把屏幕矩形直接映射到世界坐标，因此 quad 坐标就是普通世界坐标，能与 `CLayout` 的常量逐项对齐；若给背景加非零视差，装饰会随镜头漂移，桌面就对不上出牌行了。

### 13.2 结构：`CQuad` 是 152 字节

`CQuad`（`src/game/mapitems.h:336-348`）的字段与大小：

| 字段 | 类型 | 字节 |
| --- | --- | --- |
| `m_aPoints[5]` | `CPoint` = 2×int32 | 40 |
| `m_aColors[4]` | `CColor` = 4×int32 | 64 |
| `m_aTexcoords[4]` | `CPoint` | 32 |
| `m_PosEnv` / `m_PosEnvOffset` / `m_ColorEnv` / `m_ColorEnvOffset` | int | 16 |

合计 38 个 int、**152 字节**。生成器首版把这项写成了 208，会导致 `check_map` 的 data 大小断言与逐 quad 解析同时错位；现行值是 `(5*2 + 4*4 + 4*2 + 4) * 4 = 152`。

点序取编辑器默认值 `层左上、右上、左下、右下、中心`（`src/game/editor/mapitems/layer_quads.cpp:42-82`），因为渲染器按 `m_aPoints[j]` 直接取第 j 个顶点（`src/game/map/render_layer.cpp:1165-1182`）。坐标是 22.10 定点（世界单位乘 1024），`m_aTexcoords` 固定为单位正方形；`m_Image = -1` 时渲染器走无贴图路径，顶点色直接取自 `m_aColors`。层头 `CMapItemLayerQuads` 为 40 字节（3 个 `CMapItemLayer` int + `m_Version` + `m_NumQuads` + `m_Data` + `m_Image` + `m_aName[3]`），`m_Version = 2`、`m_Layer.m_Version = 0`，与编辑器写盘一致（`src/game/editor/mapitems/map_io.cpp:289-301`）。

### 13.3 几何：为什么用水平条带而不是多边形

四边形的四个顶点只够描述梯形，画不出椭圆。用三角扇需要第五个点当扇心、且要把顶点按两三角拆开，与上述固定顶点序冲突；改用**水平条带**：每个条带是一个梯形 quad，左右横坐标由椭圆方程 $x = \pm r_x\sqrt{1 - (y/r_y)^2}$ 求出，相邻条带共享边界颜色，因此纵向渐变连续。椭圆环同理，内圈半径减去线宽。整张地图共 **556 个 quad**、84512 字节 quad 数据，压缩后文件 12328 字节。

### 13.4 装饰内容

| 层次 | 内容 | 坐标 |
| --- | --- | --- |
| 地面 | 全屏渐暗矩形 | y ∈ [-340, 820] |
| 墙面 | 分段护板加金色细线、踢脚线 | y ∈ [-900, -340] |
| 阴影 | 三层递减不透明度的椭圆壳 | 桌面 + (8, 14) |
| 木框 | 半轴 360×270，左右两侧压暗 | 中心 (0, -100) |
| 金线 | 半轴 344×254 | 同上 |
| 深缝 | 半轴 337×247 | 同上 |
| 毛毡 | 半轴 330×240，墨绿渐变 | 同上 |
| 缝线 | 毛毡内 14 单位处 3 单位宽椭圆环 | 同上内缩 |
| 暖光池 | 半轴 214×148 的低透明度椭圆 | (0, -126) |
| 黄铜铆钉 | 8 颗，沿木框内侧均布 | 椭圆参数角 |
| 座垫 | 左右各一个椭圆加深色内芯，落在 `OTHER_LEFT_X/-RIGHT_X = ∓160` | (±160, -240) |
| 筹码 | 红白条纹圆片，桌外下方 | (±168…±330, 178…246) |
| 花色 | 地板上的菱形点缀 | (±434, -300 / -230) |

毛毡下半边缘到 y = 140，仍低于按钮行 `BUTTON_Y = 90` 与手牌首行 `HAND_Y = 200`；左右半轴 330 也小于可视半宽 636，因此装饰不会压住任何可交互图元。装饰全部在背景层，服务端投射的 Tee 与卡牌始终绘制在其上。

### 13.5 离线构图的核对方式

由于本环境拿不到客户端像素（第 10 节），构图用两条离线路径核对，两者都只读同一个 `.map` 文件：

- `bohrium/doudizhu_m1/preview_map.py` 解码 datafile 与 quad 数组，用 matplotlib 按 painter 顺序画出 556 个 quad，并叠加 `presentation.h` 的布局常量轮廓（本地 Tee、两个对手位、手牌行、按钮行、桌面行）。输出 `bohrium/doudizhu_m1/map-preview.png`。
- `bohrium/doudizhu_m1/ascii_map.py` 按世界坐标网格采样，取最后命中的 quad，按色相与亮度打成字符栅格，用来在纯文本下确认层次与构图。

这两者验证的是文件内容与几何关系，**不是客户端渲染结果**；实际观感仍需用户在桌面查看。

## 14. 资源准备房间（第五轮）

### 14.1 开关与默认值

新增 `sv_ddz_resource_room`（`CFGFLAG_SERVER`，默认 **0**，取值 0–1）。默认 0 时保留第四轮的直接入座路径：客户端连上即尝试占座，失败退为观众，行为与本轮之前完全一致。设 1 后，客户端连上先进入大厅，不占座，必须点 `SKINS` 逐个查看资源、点 `JOIN` 主动入座。两份配置 `bohrium/doudizhu_m1/server_solo.cfg` 与 `server_ddz.cfg` 都设为 1。

### 14.2 三个阶段与两个按钮

| 状态 | `m_ResourceRoom` | 屏幕中央的 Tee | 按钮槽位 2 | 按钮槽位 3 |
| --- | --- | --- | --- | --- |
| 大厅 | 不在房间 | 本地角色原地站立（`TEAM_RED` + `TEAM_SUPER`，可自由移动） | `Skins` | `Join` |
| 资源房间 | `InSkinRoom == true` | 与大厅相同 | `Join` | `Exit` |
| 已入座 | 不在房间 | 座位 Tee | 阶段按钮 | 阶段按钮 |

进入方式只有鼠标点击：`HandleLobbyInput` 校验 pointer 与 id，取 `ViewerRelativeTarget` 做命中测试，`FirePressed` 上升沿才分派 `TryPressRoomButton`；同一帧内清掉移动、跳跃与拖拽输入，未入座的玩家因此不会因为按空格而意外入座。房间不进 `m_Session`，不改任何牌局状态。

### 14.3 73 项清单

`resources.cpp` 里 `CResourceTable` 用固定顺序构造，`ResourceSkinIndex` 做名字到下标的反查：

| 区段 | 下标 | 数量 | 来源 |
| --- | --- | --- | --- |
| 52 张花色牌 | 0–51 | 52 | 花色外层 × 点数内层，与 `generate_assets.py` 的 `ALL_CARD_KEYS` 顺序一致 |
| 大小王 | 52–53 | 2 | `ddz1_jb`、`ddz1_jr` |
| 牌背 | 54 | 1 | `ddz1_back` |
| 空框按钮 | 55 | 1 | `ddz1_button` |
| 带字按钮 | 56–72 | 17 | `ready`、`bid1`–`bid3`、`nobid`、`rob`、`norob`、`show`、`noshow`、`double`、`play`、`pass`、`ai`、`human`、`skins`、`join`、`exit` |

`RESOURCE_SKIN_COUNT = 73` 与 `static_assert` 一起保证清单、标签数组与生成器三者不脱节；单测 `ResourceManifestCoversEveryTableSkin` 再核一遍前缀、长度上限与整副牌的可反查性。

### 14.4 网格布局与不遮挡

15 列 × 5 行，`RESOURCE_STEP_X = RESOURCE_STEP_Y = 58`，首格 `(-406, -330)`。Tee 渲染体 64 单位，58 的间距留 6 单位缝隙：

- 网格占 $y \in [-362, -58]$，最低行中心 -90。
- 本地 Tee 占 $y \in [-32, 32]$，与网格最低行下边 -58 相距 26 单位。
- 按钮行 `BUTTON_Y = 90` 占 $[58, 122]$，与网格最低行下边 -58 相距 116 单位。

三者互不相交，单测 `ResourceGridClearsTheLocalTeeAndTheButtonRow` 把它写成断言。网格左右各 406 单位，超出 `MAX_AIM_DISTANCE = 360`，但资源项本身不需要命中——它们只用于显示；需要点击的只有 `JOIN`/`EXIT`。按 `CLayout::ButtonOffset`（`Center = (3-1)\times0.5 = 1`、`BUTTON_SPACING = 96`），大厅里 `Skins`/`Join` 在槽位 2、3，中心分别为 **(96, 90)** 与 **(192, 90)**；资源房间里 `Join`/`Exit` 也在槽位 2、3，中心相同。两个中心距原点 $\sqrt{96^2+90^2} \approx 132$ 与 $\sqrt{192^2+90^2} \approx 212$，均在 360 以内。命中半径 42 小于半间距 48，所以按钮之间留有 6 单位空档，光标必须落在中心附近而不能卡在两个槽位中间。

### 14.5 只给本人看，且不动真实 id

`CVisualId::COUNT` 已是 112，再加 73 会超过 `MAX_CLIENTS = 128` 并触发 `static_assert`。因此资源项**复用现有槽位**：`ResourceSlot` 把 0–19 映到 `OwnCard`、20–39 到 `PlayedCard`、40–41 到 `Button(0/1)`、42 到 `Hint`、43–45 到 `SeatToggle`、46–49 到 `Avatar`、50–72 到 `OpponentBack`。这些槽位在资源投影里与桌面投影互斥（同一观察者只会走其中一条路径），`Button(2)`/`Button(3)` 留空给 `JOIN`/`EXIT`。

逐观察者的选择发生在 `Snap(SnappingClient)`：只有 `SnappingClient >= 0`、开关为 1、该客户端未入座、且 `InSkinRoom(SnappingClient)` 为真时，才用 `BuildResourceProjection` 替换 `BuildProjection`；其余观察者（包括观众与 demo）走原路径，看不到任何资源项。`SnapProjection` 只改发给该客户端的 `PlayerInfo`/`ClientInfo` 与 tee 列表，服务端 `CPlayer` 的真实 client id、座位与会话状态都不变，因此同一时刻其他客户端收到的快照与不带资源房间时完全一致。单测 `ResourceIdsStayClearOfRealClients` 用两个不同 viewer 复核了 id 不落在 viewer 或已占用 id 上。

`CResourceRoom` 的全部状态是 `bool m_aSkinRoom[MAX_CLIENTS]`，`ClearAll` 在 `OnReset` 里调用，`Clear` 在 `OnPlayerDisconnect` 里调用，房间因此不会跨局或跨连接残留。

### 14.6 验证边界

本节结论来自服务端快照结构、几何推导与 80 项单元测试，**不含任何客户端像素证据**（原因见第 10 节）。网格的实际观感、按钮文字的可读性、以及其他客户端确实看不到网格这三点，需要在用户桌面按第 10 节的清单逐项确认。
