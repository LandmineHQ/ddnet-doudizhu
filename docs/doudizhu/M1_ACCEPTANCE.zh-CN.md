# 斗地主 M1 呈现原型：六项验收

> **历史文档，不是当前行为说明。** 当前三区域版本（资源加载房 → 大厅 → 正桌，76 项资源清单，`LOAD`/`JOIN`/`SPECTATE`/`LEAVE`，旁观视图，按连接保存的加载状态）的验收口径见 [M2_ACCEPTANCE.zh-CN.md](M2_ACCEPTANCE.zh-CN.md)。本文的六项判据、80 项单测、73 项皮肤、`SKINS`/`EXIT` 房间、全员空名与 112 个虚拟 id 都属于已被取代的旧版本，正文保留为历史记录。
>
> 状态：**六项判据在服务端快照层面通过，但其证据取自旧配置**。①–⑤ 由服务端实际快照值判定，⑥ 由真实输入路径的驱动日志与逐步骤快照判定；客户端像素渲染在本环境不可验证，原因见第 1.2 节。六项判据判定的是服务端发出的快照值，不是客户端屏幕像素，两者不得混同。
> 本轮（2026-12-11，第五轮）新增资源准备房间：`sv_ddz_resource_room`（默认 **0**，两份 cfg 设 1）开启后，客户端连上先进大厅而不占座，必须用鼠标点 `SKINS` 打开一个 15 列×5 行、包含全部 **73** 项皮肤的网格，再点 `JOIN` 入座或点 `EXIT` 回大厅。网格只发给处于该房间的那个观察者（逐观察者快照，`CVisualId::COUNT` 仍为 112），真实 client id 不变。单元测试由 73 项增至 **80 项**，皮肤由 70 增至 **73**（新增 `skins`、`join`、`exit` 三个带字按钮）。资源房间只经服务端快照、几何推导与单元测试验证，**无客户端像素证据**。见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md) 第 14 节。
> 本轮（2026-12-11，第四轮）两项修正：① 修掉"AI 切回 human、按 Ready、再切回 AI 后永久停在 LOBBY"的卡死，开局检查从 `Ready()` 抽为可轮询的 `CTableSession::TryStartFullTable()`，控制器每 tick 调 `StartHandWhenLobbyReady()`；同时修掉"第二局一个真人加两个 AI 按 Ready 却不开局"：`EndHandToLobby()` 与 `ResetToLobby()` 只清真人 ready（`m_Ready = m_Bot`），`OnReset()` 把 bot 座位交还为空位；② 因为本地 Tee 固定遮挡屏幕中心，对手与桌面行整体上移（`OTHER_Y -260`、`TABLE_CENTER_Y -100`、对手收窄到 ±160），并给专属地图加上背景 quad 装饰（556 个 quad，12328 字节）。单元测试由 70 项增至 **73 项**。
> 本轮（2026-12-11，第三轮）四项改造：① 所有出牌统一落在屏幕中央的桌子行 `TABLE_CENTER_Y = -20`，终点只由本次张数决定；② bot 每次出手前强制 50 tick（约 1 秒）思考（`doudizhu::CBotThinkGate`）；③ LOBBY 阶段对手头顶出现 `AI` / `HUMAN` 开关，可为空座位开关 bot；④ 手牌、按钮、提示与桌面行整体下移，20 张手牌仍全部在 360 瞄准半径内。单元测试由 63 项增至 **70 项**，皮肤由 68 增至 **70**，`CVisualId::COUNT` 由 89 增至 **112**。设计理由、参数与新增测试见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md)。
> 本轮（2026-12-11，第二轮）新增呈现层改造：快照名称与武器清空、提示 Tee、freeze 倒计时条、出牌与洗牌发牌动画、左键拖动选牌、`sv_max_clients 128`；单元测试由 56 项增至 **63 项**。设计理由、参数与新增测试见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md)。
> 上一轮（2026-12-11，第一轮）交付三项：专属地图 `data/maps/doudizhu.map`、服务端补位开关 `sv_ddz_bots`（单客户端即可开局）、20 张手牌两行布局；单元测试由 46 项增至 56 项。
> **全部 1202 份 `projection-*.csv`（1199 份逐步骤历史快照与 3 份各观察者最新快照）与本文六项结论仅对旧 `sv_map dm1` 与 6 张可见手牌布局成立**；新地图、之后两轮的布局与呈现层改造下均未复跑三客户端判据。这些文件不得作为本轮呈现效果的证据。
> 基线：工作树 `doudizhu-master`，跟踪 `origin/master`，提交 `a5bc19b55ce06fb1192b537b14dfe9f3c9390982`，其上叠加未提交的服务端改动（未提交、未推送）。
> 判据脚本：`tools/doudizhu/check_projection.py`，退出码 0 表示六项判据全部满足。该脚本的 `HAND_Y`、`HAND_ROW_STEP_Y` 与 `TABLE_CENTER_Y` 当前为 `200.0`、`56.0` 与 `-100.0`（`OTHER_RIGHT_X` / `OTHER_LEFT_X` / `OTHER_Y` 为 `160.0` / `-160.0` / `-260.0`），抬起量断言的期望值因此为 `HAND_Y - HAND_SELECTED_LIFT = 174`；牌面识别已由名称改为皮肤（`FACE_SKIN` 正则 `^ddz1_(?:(?:[2-9]|10|[jqka2])[shcd]|jb|jr)$`），并新增"牌面名称必须为空"断言；第 5 项的 freeze 断言改为"只允许头像携带，且窗口长度可用"。本文引用的旧 CSV 不再与现行脚本配套。复核新布局须重新运行三客户端验收并重新生成快照。

## 0. 一键运行

默认单客户端。服务端加载 `server_solo.cfg`，由 `sv_ddz_bots` 补满另外两个座位，一个客户端即可开一局：

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu
pwsh -NoProfile -File bohrium\doudizhu_m1\run-m1.ps1
```

三客户端验收（`server_ddz.cfg` 的自动驱动接管座位 1、2，用于收集逐观察者快照）须显式指定客户端：

```powershell
pwsh -NoProfile -File bohrium\doudizhu_m1\run-m1.ps1 -Clients a,b,c
```

脚本参数为 `-Clients`（取值 `a`/`b`/`c`，默认 `a`）与 `-Config`（显式覆盖配置，相对路径按仓库根解析）。`-Clients` 只含一项时用 `server_solo.cfg`，多于一项时用 `server_ddz.cfg`。

脚本会依次：检查本窗口是否在会话输入桌面 → 清理残留进程 → 启动服务端并等到 `controller initialized` → 逐个启动客户端并等到各自的 `connected, sending info` → 逐个置前在大厅里点 `SKINS` 查看资源网格并截图、点 `EXIT` 返回、再点 `JOIN` 入座 → 用 `f10` 让每个客户端自己写出截图并复制到 `bohrium\doudizhu_m1\observer-*.png` → 仅在 `-Clients` 同时含 `a` 与 `b` 时让 A 看向 B 并再截两张 → 在 A 上点击一张手牌、按 SPACE 确认并再截两张。全过程写入 `bohrium\doudizhu_m1\m1-run-report.txt`；单人模式下会额外汇总 `bot seated` 与 `bot retired` 行，作为"一个真人足够"的证据，并统计 `lobby enter`、`room enter`、`room exit`、`seat assigned` 四类日志行；若 20 秒内 `seat assigned` 数不足客户端数，报告写 `WARNING` 并列出 `join failed` 行。

脚本结束后进程会保持运行以便查看画面；确认完毕后手动关闭客户端与服务端即可。若桌面检查报 `ABORT`，说明该窗口不在输入桌面（例如通过远程服务或计划任务运行），换到本机登录后的桌面重跑。

无头验收（本环境采用）走另一条路径，见第 1.3 节：

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu
python tools\doudizhu\probe_autoplay.py
```

### 为什么在本环境拿不到客户端截图

执行代理的命令运行在独立的合成桌面 `exebox-*` 上，不是会话的输入桌面 `Default`。实测：由它派生的记事本窗口只出现在私有桌面上（`EnumWindows` 在自己桌面能看到 `Untitled - Notepad`，而 `EnumDesktopWindows(Default)` 里没有）；会话无人锁屏、屏保未运行（`SPI_GETSCREENSAVERRUNNING = 0`）、输入桌面为 `Default`、无 `LogonUI`。因此问题不是息屏，而是进程所属桌面不同：`SendInput`、`SetCursorPos`、`SetForegroundWindow` 对非输入桌面一律失败，且客户端窗口拿不到键盘焦点。

## 1. 本轮已完成与未完成

### 1.1 已完成（可核对的客观结果）

- `game-server` 与 `testrunner` 编译成功。
- `testrunner --gtest_filter='*DouDizhu*'` 的 **80 项**测试全部通过（4 个测试套件：Session 25、Cards 4、Rules 10、Presentation 41）。过滤器区分大小写，小写 `*Doudizhu*` 会返回 0 项而不是报错，不要据此判为"无测试"。第五轮新增 7 项资源房间测试：`ResourceManifestCoversEveryTableSkin`（73 项清单唯一、`ddz1_` 前缀、`MAX_SKIN_LENGTH` 上限、名字与下标正反向一致、整副牌都在前 54 项、越界与 nullptr 安全）、`ResourceButtonsCarryTheirLabels`（带字按钮标签与下标对应，`skins` = 70、`join` = 71、`exit` = 72，牌面/牌背/空框无标签）、`ResourceSlotsAreUniqueAndLeaveTheRoomButtonsFree`（0–72 槽位唯一、不占 `Button(2)`/`Button(3)`）、`ResourceProjectionListsEverySkinAndBothButtons`（73 个 `RESOURCE_SKIN` + 2 个 `BUTTON`、id 两两不同且在 `[0, MAX_CLIENTS)`、逐项字段核对、`BuildProjection` 不输出 `RESOURCE_SKIN`）、`ResourceGridClearsTheLocalTeeAndTheButtonRow`（73 个中心点唯一、行列符合常量、网格与本地 Tee 和按钮行都不相交）、`ResourceIdsStayClearOfRealClients`（两个 viewer 下资源 id 不取 viewer 或已占用 id，重复构建结果一致）、`ResourceRoomStateIsPerClient`（逐客户端进出、重复进出、单清与全清）。第四轮新增 3 项：`RetoggledBotStartsWithoutSecondReady`（复现 AI→human→Ready→AI 序列并断言能开局）、`TableRowClearsTheLocalTee`（用 64 单位渲染体断言桌面行同时避开对手背牌与本地 Tee）、`SecondHandStartsWithBotsWithoutRetoggling`（显式打完一手牌，验证 bot 座位跨手保持 ready、一个真人按 Ready 即可开第二局）。另有 `BotSeatCountsAsOccupied`、`BotSeatHasNoClientId`、`HumanTakesOverBotSeat`、`HasHumanSeat`、`HandLayoutHasTwoRows`、`AllTwentyCardsAreProjected`、`HitTestReachesLastCard`、`HitTestPicksNearest`、`HandAndButtonHitRegionsDoNotOverlap`、`BotSeatIsProjectedAsAvatar`（原名 `BotAvatarNameMarked`，第四轮改为断言头像槽与空名称）。
- 呈现层改造的服务端侧结果（均由单元测试或服务端快照字段判定，不是屏幕像素）：虚拟图元的名称全部为空、`m_Weapon` 一律为 -1；`EVisualRole::HINT` 只在行动者视角出现，文本 `SPACE / CLICK`；`DDNetCharacter.m_FreezeStart/End` 只写给当前行动座位，且窗口长度固定为 `StateDurationTicks()`；DEALING 阶段只发 `CARD_BACK` 与 `ddz1_back`；出牌在 12 tick 内从出牌者座位插值到按本次张数居中的 `TABLE_CENTER_Y = -100` 行；虚拟图元 id 改为逐观察者映射（`CVisualId::COUNT = 112`），`sv_max_clients 128`。参数与依据见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md) 第 2 至 8 节、第 12 与 13 节。
- bot 节奏：`server-solo.log` 中 39 条 `bot action` 全部带 `think_ticks=50`，无其它取值，`bot action rejected` 0 条。说明 bot 在真实服务端链路上也遵守 1 秒思考，而不只是单元测试里的纯函数行为。第四轮后又复跑 90 秒：24 条 `bot action` 仍全为 `think_ticks=50`，`rejected` 0，`input confirm 8`、`rejected 0`、`invalid header 0`、`failed to load 0`。资源房间代码落盘后再复跑一次 90 秒（`sv_ddz_resource_room 0` 保持旧入座路径）：27 条 `bot action` 全为 `think_ticks=50`，`seat assigned 1`、`input confirm 10`、`rejected 0`、`unplayable 0`、`invalid header 0`、`failed to load 0`。
- 对手座位 AI 开关：LOBBY、无 client id 的对手各一个 `BUTTON` 槽位（`CVisualId::SEAT_TOGGLES`），皮肤 `ddz1_button_ai` / `ddz1_button_human`；显示条件、命中半径与槽位互异由单元测试 `LobbyOffersSeatSwitches`、`SeatSwitchHitTest`、`SeatSwitchSlotsAreDisjoint` 覆盖。**“显式关闭不被 `FillBots` 填回”只有代码路径证据，无单测**：`ToggleSeatBot`（`gamemodes/doudizhu.cpp:1402`）在 `SetBot` 后写 `m_aBotChoice[TargetSeat] = EnableBot ? 1 : 0`，`FillBots`（`:353`）在 `m_aBotChoice[Seat] == 0` 时直接跳过，真人入座与断线时该选择重置为 -1（`:130`、`:949`、`:989`）。**其视觉位置与点击体验同样未经像素验收**。
- 全桌就绪自动开局：`TryStartFullTable()` 与 `StartHandWhenLobbyReady()` 修复了“座位被切成空位后再切回 bot 就永久停在 LOBBY”的卡死，由 `RetoggledBotStartsWithoutSecondReady` 覆盖，该测试完整复现了用户报告的操作序列。**该修复的运行期证据只有这项单测**：`solo_input_probe.ps1` 走的是真人按 Ready 的主路径，不经 AI 切换分支，因此日志中 `lobby auto start` 为 0 条（第四轮复跑已确认），真实点击序列待用户桌面复核。
- 17 个带字按钮皮肤 `ddz1_button_<label>` 已由 `generate_assets.py --all` 实际生成；该目录下 `ddz1_*.png` 现为 **73** 个（52 张牌面 + `jb`/`jr` + 1 牌背 + 1 空框按钮 + 17 带字按钮），实测输出 `generated 73 skin files`。第五轮追加的 `ddz1_button_skins.png`、`ddz1_button_join.png`、`ddz1_button_exit.png` 均已生成。
- 服务端在 `-f server_solo.cfg` 下启动，日志出现 `doudizhu: controller initialized; seat_count=3`，说明斗地主控制器已接管，而非原生 DDNet 控制器。
- 专属地图被引擎实际加载：`maps/doudizhu.map sha256 is 71588b07837c77acc891ec8db673c25844ac3a156b12b9b0d83492d01aa5df2b`，全文无 `invalid header`、无 `failed to load map`（`bohrium/doudizhu_m1/server-solo.log`）。地图 12328 字节，含 **556 个 quad**（84512 字节 quad 数据）、两个组（组 0 为无贴图背景 quad 层 `m_Image = -1`，组 1 为原 100×100 game tile 层，两组 offset 与 parallax 均为 0），加载与渲染路径依据见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md) 第 13 节。
- 单人链路：日志给出 1 条 `seat assigned`、2 条 `bot seated`、39 条 `bot action`（全部 `think_ticks=50`）、0 条 rejected，会话按 bidding → robbing → reveal → playing 推进。详见第 6.5 节。
- 三客户端（旧配置 `dm1` + 6 张可见手牌）：三条 `seat assigned`（`client_id=0/1/2` 对应 `seat=0/1/2`），三个客户端窗口均创建成功、客户区 1920×1080、标题 `DDNet Client`；无头驱动把会话推进过 LOBBY、BIDDING、ROBBING、PLAYING，座位 0 经真实 `HandleDirectInput` 完成点选、抬起与跳跃确认，`check_projection.py` 退出码 0。
- 默认启动只起一个客户端（`run-a`）。

### 1.2 未完成：客户端像素渲染

**六项判据不是从屏幕像素读出的**，而是从服务端快照值读出的。原因有两层，均为实测确证。

第一层，输入注入不可用。诊断结果：

```text
winsta           = WinSta0
thread desktop   = exebox-<随机后缀>
input desktop    = Default
same desktop     = False
GetForegroundWindow() = 0x0
```

后果逐条实测：

| 手段 | 结果 |
|---|---|
| `SendInput`（键盘、鼠标） | 返回 0，事件被系统拒绝，`GetLastError() = 5`（ACCESS_DENIED） |
| `SetForegroundWindow` | 返回 False，即使先 `AttachThreadInput` 仍为 False，前台窗口恒为 `0x0` |
| `SetCursorPos` | 返回 False，光标恒为 `(0,0)` |
| `PostMessage(WM_KEYDOWN/WM_KEYUP)` | 返回 True 但无效：绑定了 `f10 = screenshot` 的客户端没有写出任何 PNG |
| `EnumWindows`（同一进程内启动的记事本） | 0 个顶层窗口 |
| `BitBlt` + `GetDIBits` 抓客户区 | 只能取到窗口边框：`bohrium/doudizhu_m1/capture-attempt-bitblt.png` 中 96.72% 像素为 `(0,0,0)`，其余 3.28% 是白色标题栏与边框，OpenGL 后缓冲不经 GDI 暴露 |

第二层，即使输入能注入、或由服务端脉冲触发客户端自截图，客户端截图路径本身还有焦点门槛。这一层是本轮新增的源码闭环，也是"零 PNG 且零错误日志"的唯一解释：

- `CGraphics_Threaded::ScreenshotDirect`（`src/engine/client/graphics_threaded.cpp:701-727`）先 `if(!m_DoScreenshot) return;`，再 `m_DoScreenshot = false;`（`:705`），随后 `if(!WindowActive()) return;`（`:706`）。**门槛在清标志之后、读取像素之前**，所以一次未通过的尝试不会重试。
- `WindowActive()` 由后端实现：`int CGraphicsBackend_SDL_GL::WindowActive()` 返回 `m_pWindow && SDL_GetWindowFlags(m_pWindow) & SDL_WINDOW_INPUT_FOCUS`（`src/engine/client/backend_sdl.cpp:1542-1545`），转发点在 `src/engine/client/graphics_threaded.cpp:2660-2663`。
- `CClient::AutoScreenshot_Start`（`src/engine/client/client.cpp:3750-3757`）仅当 `cl_auto_screenshot` 为真时调用 `Graphics()->TakeScreenshot("auto/autoscreen")`；`TakeScreenshot`（`src/engine/client/graphics_threaded.cpp:2706-2713`）**只置 `m_DoScreenshot = true`，不打任何日志**。
- 于是：`m_DoScreenshot` 有置位、无 PNG、也无 `Failed to create screenshot`（该行只在像素读取失败时打出，`:725`），三者同时成立只能是卡在 `WindowActive()`。
- **game-over 脉冲确实送达**，可排除"服务端没触发"这一可能：`bohrium/doudizhu_m1/run-a/client-a-autoplay.txt` 中 `demo_recorder: Recording to ...` 与 `demo_recorder: Stopped recording to ...` 每 6 秒成对出现，共 27 条；自动录制由 `CGameClient::OnStartGame` 触发，自动截图由 `OnGameOver`（`src/game/client/gameclient.cpp:1289-1293`）触发 `AutoScreenshot_Start`，两者同源。脉冲有效，失败点在客户端截图门槛。
- 该门槛属客户端源码，修复它违反"只改服务端"红线，故不修。像素级复核须在交互式桌面执行第 0 节脚本。

### 1.3 无头验收路径

既然像素不可读，验收改为读取**服务端为该观察者构造的投影值**。`sv_ddz_test_projection_dir` 让控制器把 `Snap()` 里实际赋给网络对象的值抄成 CSV，一观察者一份；`check_projection.py` 解析这些 CSV 与 `server.log`，逐项断言。这条路径覆盖了服务端可控的全部呈现决策（对象 id、皮肤名、坐标、眼朝向、标志位、可见性），**不覆盖**客户端的纹理加载、缩放与字体渲染。

## 2. 交付的工具

| 文件 | 用途 |
|---|---|
| `tools/doudizhu/check_projection.py` | **唯一可复现判据**：解析投影 CSV 与 `server.log`，逐项 PASS/FAIL，退出码非 0 表示有 FAIL |
| `tools/doudizhu/probe_autoplay.py` | 端到端驱动：起服务端与客户端，判定后串行调用 `check_projection.py`，避免与服务端并发写日志造成读竞态 |
| `tools/doudizhu/make_map.py` | 生成专属地图 `data/maps/doudizhu.map`；整数按主机字节序写入，生成后自检结构、边界与内容 |
| `tools/doudizhu/generate_assets.py` | 生成 52 张牌面、牌背、空框按钮与 17 个带字按钮 `ddz1_button_<label>` 到 `build-client/data/skins/ddz1_*.png`，共 73 个 |
| `bohrium/doudizhu_m1/run-m1.ps1` | 交互式桌面一键验收：桌面检查、启动两端、注入真实输入、收集客户端自写截图；默认单客户端 |
| `bohrium/doudizhu_m1/server_solo.cfg` | 单人模式配置：`sv_gametype doudizhu`、`sv_map doudizhu`、`sv_ddz_bots 1`、`loglevel 1`、六个 `sv_ddz_test_*` 全 0，日志写 `server-solo.log` |
| `bohrium/doudizhu_m1/server_ddz.cfg` | 三客户端验收配置：`sv_gametype doudizhu`、`sv_map doudizhu`、`sv_port 8303`、`bindaddr 127.0.0.1`、`sv_ipv4only 1`、econ 8889、`logfile` 绝对路径、`sv_ddz_test_input 0`（第五轮改为 0，入座由脚本点击完成）与其余四个 `sv_ddz_test_*` 开关开启、`sv_ddz_resource_room 1` |
| `bohrium/doudizhu_m1/run-a/b/c/storage.cfg` | 每个实例独立的 `storage` 路径，互不共享设置与截图目录 |
| `bohrium/doudizhu_m1/run-a/b/c/user/autoexec_client.cfg` | 各自 `player_name`、`connect 127.0.0.1:8303`、`gfx_fullscreen 0`、`cl_dyncam 0`、`cl_mouse_max_distance 400`、`cl_show_others_alpha 100`、`cl_auto_screenshot 1` |
| `tools/doudizhu/m1_drive.py` | Python 版交互式全流程驱动；开头检查输入桌面，不在交互式桌面时以退出码 3 结束 |
| `tools/doudizhu/m1_capture.py` | 分项操作：`econ`、`windows`、`focus`、`key`、`move`、`click`、`shot` |

`m1_drive.py` 与 `m1_capture.py` 都会先比较 `GetThreadDesktop` 与 `OpenInputDesktop`，不一致即打印双方名称并以退出码 3 结束，避免产出误导性结果。

## 3. 验收开关的分工

全部为 `CFGFLAG_SERVER`、默认关闭、仅用于本地验收，不得用于生产服务器。它们不是产品功能。`sv_ddz_bots` 与它们性质不同：它是产品开关，默认也为 0。

| 开关 | 默认 | 职责 | 位置 |
|---|---|---|---|
| `sv_ddz_test_auto` | 0 | 自动推进**座位 1、2**；`sv_ddz_test_input` 开启时跳过座位 0 | `gamemodes/doudizhu.cpp:670`；`SeatZeroIsDriven` 见 `:161` |
| `sv_ddz_test_auto_ticks` | 50 | 两次自动动作之间的 tick 间隔 | `:254`、`:260` |
| `sv_ddz_test_input` | 0 | **全阶段**驱动座位 0 走真实 `HandleDirectInput`，含 LOBBY 的 Ready | `:672` → `DriveInputForTest:490` → `DriveButtonForTest:389` |
| `sv_ddz_test_look` | 0 | 每 200 tick 扫掠**座位 1** 的朝向目标 `{-1, 0, 2}` 并打日志 | `:685` → `SweepLookTargetForTest:368` |
| `sv_ddz_test_gameover` | 0 | 置 game-over 标志，让客户端走自动截图分支 | `:691` |
| `sv_ddz_test_projection_dir` | 空 | 逐观察者导出投影表；同时导出逐步骤历史快照 | `:1402` → `DumpProjectionForTest:1412`，历史快照上限 `MAX_TEST_PROJECTION_HISTORY = 800`（`doudizhu.h:80`） |
| `sv_ddz_bots` | 0 | **产品开关**：在 LOBBY 把空座填成服务端驱动的座位，使一个真人即可开局 | `:678` → `FillBots:272` |
| `sv_ddz_resource_room` | 0 | **产品开关（第五轮）**：开启后客户端先进大厅不占座，需点 `SKINS` 看资源网格、点 `JOIN` 入座；关闭时保持直接入座路径 | `OnPlayerConnect` → `TryJoinTable` / `HandleLobbyInput` / `Snap` |

`sv_ddz_resource_room` 不属于验收脚手架，与 `sv_ddz_test_*` 分开看待：它改变的是真实玩家进服后的流程，因此默认值虽为 0，两份本地配置都已设为 1。由于开启后客户端不再自动占座，`server_ddz.cfg` 的 `sv_ddz_test_input` 已由 1 改为 **0**：该驱动只驱动座位 0，而未入座时它走 `HandleLobbyInput` 分支、不会点 `JOIN`；三客户端的入座改由 `run-m1.ps1` 用真实鼠标点击完成。`sv_ddz_test_auto` 仍拥有座位 1、2。

变量声明在 `src/engine/shared/config_variables.h:479-482`、`:488`、`:492`、`:498`；`sv_ddz_resource_room` 紧接在 `SvDdzBots` 之后声明。

四点必须说明：

1. `auto` 与 `input` 是**分工而非互斥**。`CTableSession::Tick`（`src/game/server/doudizhu/session.cpp:956-988`）只在 deadline 到期时对 BIDDING 及以后的状态调用 `Delegate`，LOBBY 分支落到 `default` 把 `m_Deadline` 置 -1（`:984-986`），没有任何自动委托。关掉 `auto` 会永久停在 LOBBY，座位 1、2 永不入座；关掉 `input` 则没有真实的鼠标与跳跃路径。两者必须同开。
2. 扫掠改扫**座位 1** 而非座位 0，因为瞄准手牌与看向对手共用同一输入字段。`UpdateLookTarget`（`gamemodes/doudizhu.cpp:1247`）在 `|x| <= |y| * 0.5` 时把朝向置 -1（低头看牌）；驱动座位 0 出牌时每帧都瞄准自己的手牌，朝向恒被覆盖，座位 0 在该设计下无法保持"看向对手"的状态。
3. `sv_ipv4only` 默认 0（`src/engine/shared/config_variables.h:463`）。配 `bindaddr 127.0.0.1` 时必须同时置 `sv_ipv4only 1`，否则服务端在 IPv6 socket 上报 `10049`（EADDRNOTAVAIL）。
4. `sv_ddz_bots` 与 `sv_ddz_test_auto` 互斥：`FillBots` 在 `sv_ddz_test_auto` 非零时直接返回（`gamemodes/doudizhu.cpp:276-277`），两者永不同时驱动同一座位。

`bohrium/doudizhu_m1/` 下的 1202 份 `projection-*.csv`（`projection-viewer0/1/2.csv` 各一份最新快照，其余 1199 份为 `-t<tick>-step<n>` 逐步骤历史快照）是旧配置的判定依据，全数保留。如需清理，先改 `check_projection.py` 的 `M1` 常量与 `snapshots_in_window()` 的路径拼接，否则判定不可复现。

## 4. 启动步骤（在交互式桌面执行）

单人模式（推荐，一个客户端）：

```powershell
Set-Location D:\test\ddnet_edge_aim\ddnet_doudizhu
.\build\DDNet-Server.exe -f D:/test/ddnet_edge_aim/ddnet_doudizhu/bohrium/doudizhu_m1/server_solo.cfg
Start-Process .\build-client\DDNet.exe -WorkingDirectory .\bohrium\doudizhu_m1\run-a
```

两份配置都开了 `sv_ddz_resource_room 1`，因此客户端连上后**先停在大厅**（不占座，角色可原地移动）：把鼠标移到右侧 `SKINS` 点一下看 73 项资源网格，点 `EXIT` 回大厅，再点 `JOIN` 入座。入座后两个 bot 补位，按 Space Ready 开局。若想跳过资源房间、直接入座，把该变量改为 0 即可。

三客户端验收：

```powershell
Set-Location D:\test\ddnet_edge_aim\ddnet_doudizhu

# 服务端（保持窗口不关闭）
.\build\DDNet-Server.exe -f D:/test/ddnet_edge_aim/ddnet_doudizhu/bohrium/doudizhu_m1/server_ddz.cfg

# 三个客户端，各自的工作目录决定读哪份 storage.cfg 与 autoexec_client.cfg
Start-Process .\build-client\DDNet.exe -WorkingDirectory .\bohrium\doudizhu_m1\run-a
Start-Process .\build-client\DDNet.exe -WorkingDirectory .\bohrium\doudizhu_m1\run-b
Start-Process .\build-client\DDNet.exe -WorkingDirectory .\bohrium\doudizhu_m1\run-c
```

或一步到底：

```powershell
pwsh -NoProfile -File bohrium\doudizhu_m1\run-m1.ps1                 # 单人
pwsh -NoProfile -File bohrium\doudizhu_m1\run-m1.ps1 -Clients a,b,c  # 三端
```

前提是 `build\` 与 `build-client\` 目录下已有 MinGW 运行库（`libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll`），否则进程以 `0xC0000139`（`STATUS_ENTRYPOINT_NOT_FOUND`）退出。2026-12-11 实测过一次这种失败：`build\libwinpthread-1.dll` 为 56466 字节的旧副本，与工具链 `C:\Users\z1216\scoop\apps\mingw\current\bin\libwinpthread-1.dll`（56832 字节）不匹配，`testrunner.exe` 启动即退且零输出。修正方法是从工具链目录复制同名三个 DLL 覆盖构建目录，不必重编译。

## 5. 六项验收

每项的判据分两层：**服务端快照值**（已实测，但证据取自旧 `dm1` 配置与 6 张可见手牌布局，下称"已判"）与**客户端像素**（须交互式桌面，下称"待判"）。像素层的判读方法一并给出，供复核者使用。

### 5.1 本地 Tee 恒居桌面原点

- 已判（快照）：`bohrium/doudizhu_m1/projection-viewer0.csv` 在 tick 3980 的首行为 `avatar, id=0, seat=0, relativeSeat=0, x=0, y=0`；viewer1、viewer2 各自快照的 rel-0 行同样为 `(0,0)`。
- 依据：入座客户端的角色被固定在 `TableOrigin()`（`gamemodes/doudizhu.cpp:845-846`，`TableOrigin()` 本身定义于 `doudizhu.h:22`）；相机跟随本地角色，`cl_dyncam 0` 且 `CCameraInfo::Reset`（`src/game/server/player.cpp:1169`）把 `m_Zoom` 置 1、`m_Deadzone` 与 `m_FollowFactor` 置 0，使 `ConvertTargetToWorld`（`:1121`）退化为 `Position + Target`。
- 待判（像素）：三张截图里自己那个 Tee 都位于画面正中，桌面其余元素围绕它排布。截图 `observer-a.png`、`observer-b.png`、`observer-c.png`。

### 5.2 相对座位一致

- 已判（快照）：`projection-viewer0.csv` 中 `avatar seat=1 relativeSeat=1 (260,-170)`、`seat=2 relativeSeat=2 (-260,-170)`；`projection-viewer1-t1278-step4.csv` 中 `seat=0 relativeSeat=2`、`seat=2 relativeSeat=1`，即 B 视角里 A 在左、C 在右；`projection-viewer2-t1282-step0.csv` 中 `seat=0 relativeSeat=1`、`seat=1 relativeSeat=2`。三视角的座位编号各不相同，相对布局一致。
- 依据：`RelativeSeat(Seat, ViewerSeat, SeatCount) = ((Seat - ViewerSeat) mod N + N) mod N`（`src/game/server/doudizhu/presentation.cpp:120-127`）；`CLayout::SeatOffset`（`:129-151`）把相对座位 1 映射到 `OTHER_RIGHT_X = +260`、相对座位 2 映射到 `OTHER_LEFT_X = -260`，`OTHER_Y = -170`（`presentation.h:189-191`）。
- 待判（像素）：A 视角里 B 在右上、C 在左上；B 视角里 C 在右上、A 在左上；C 视角里 A 在右上、B 在左上。

### 5.3 牌面不串看

- 已判（快照，旧布局）：`projection-viewer0.csv` 的六张 `card-face` 全部 `seat=0`，皮肤为 `ddz1_5h`、`ddz1_5c`、`ddz1_8s`、`ddz1_8d`、`ddz1_9h`、`ddz1_9c`；同一快照中 10 行 `card-back` 全部为 `ddz1_back`，分属相对座位 1 与 2。三份 viewer 快照中，没有任何一行 `card-face` 的 `seat` 与该观察者不同。
- 判据变化（本轮）：牌面不再靠显示名识别，而是靠皮肤（`FormatSkinName` 已不再写入名称，`FormatCard` 在呈现路径里不再调用）。`check_projection.py` 因此新增两条断言：牌面 `skin` 必须匹配 `^ddz1_(?:(?:[2-9]|10|[jqka2])[shcd]|jb|jr)$`，且 `name` 必须为空。
- 依据：`BuildProjection`（`presentation.cpp:223-500`）只对 `Relative == 0 && ViewerSeat >= 0` 投影 `CARD_FACE`（`:306-359`），其余一律 `CARD_BACK` 且皮肤固定 `ddz1_back`（`:338`、`:392`）；`Projection.m_PublicOnly = ViewerSeat < 0`（`:227`）。
- 待判（像素）：每张截图里，只有自己那一排是带点数和花色的牌面，另外两家的牌位只显示牌背纹理。
- 未覆盖：本轮无旁观者或 Demo 客户端连接，故无 `projection-spectator.csv`，旁观者隐私不由本次实测覆盖，仅由单元测试（`m_PublicOnly`、`m_ViewerSeat == -1`）覆盖。脚本对此打印 NOTE 而非 PASS。

### 5.4 眼睛朝向映射

- 已判（快照）：`server.log` 记录 `look target of seat 1 -> 0 tick=800`、`look target of seat 1 -> 2 tick=1000`。脚本按窗口 `[T, next)` 取该窗口内最早的一份快照，用 `expected_look(relative, (target - seat) mod 3)` 与导出的 `targetX/targetY` 归一化后求点积，阈值 0.999。实测输出 `NOTE eye mapping verified in 1 viewer/sweep combination(s)`。
- 依据：服务端保存的朝向是**权威座位号**（`m_aLookTargetSeat[Seat]`），投影时按同一旋转换算成相对座位（`presentation.cpp:263-281`），再由 `LookDirection`（`:207-221`）取两座位偏移之差归一化；客户端眼睛方向取自 `CNetObj_DDNetCharacter::m_TargetX/Y`，前提是 `m_JumpedTotal != -1`，服务端固定发 0。
- 待判（像素）：让 A 用鼠标指向 B（屏幕右侧），在 B 的客户端截图，A 的头像应朝向 B 所在方向；A 自己截图里也应朝向 B。再让 A 指向 C 重复一次。截图 `observer-a-when-a-looks-at-b.png`、`observer-b-when-a-looks-at-b.png`、`observer-a-when-a-looks-at-c.png`、`observer-c-when-a-looks-at-c.png`。
- 覆盖范围：只有 1 个观察者与 1 次扫掠的组合被验证，不是"全部视角 × 全部朝向"的穷举。多视角组合的验证需要更长的运行时间跨过 200 tick 的扫掠周期。

### 5.5 不透明度与冰冻外观

- 已判（快照，旧配置）：三份 viewer 快照与全部逐步骤历史快照中，每一行的 `flags = 0`、`freezeEnd = 0`、`jumpedTotal = 0`，无例外。
- 判据变化（本轮，重要）：该结论中的 `freezeEnd = 0` 已不再适用于当前代码。freeze 窗口被复用来画出牌倒计时，**当前行动座位的头像**会有非零的 `freezeStart`/`freezeEnd`，且 `jumpedTotal = 0`（满足客户端 `m_HasExtendedDisplayInfo` 的前提）。其余所有对象（手牌、牌背、已出牌、按钮、提示 Tee）仍必须为 0。`check_projection.py` 第 5 项已改写为：非头像对象携带 freeze 窗口即 FAIL；头像的窗口必须满足 `start > 0`、`end > start`，否则 FAIL；头像有可用窗口但该观察者不是行动者时打 NOTE。旧 CSV 里全零的记录不能用来判定新行为。
- 已接受的副作用：倒计时期间行动者 Tee 出现雪花粒子（`TEE_EFFECT_FROZEN`），这是用户已确认接受的外观代价；同时已通过 `GAMEINFOFLAG2_NO_SKIN_CHANGE_FOR_FROZEN` 阻止冻结换皮（否则行动者牌面会变成 ninja）。
- 依据：入座客户端经 `Teams().SetForceCharacterTeam(ClientId, TEAM_SUPER)`（`gamemodes/doudizhu.cpp:933`）被客户端当作队友，不套用 `cl_show_others_alpha`，同时禁用该角色的客户端预测；已移除 `SetSolo(true)`（Solo 会让其他 Tee 按 40% 绘制）与 `SetLiveFrozen(true)`（会渲染冰冻效果）。
- 待判（像素）：对手头像与牌背为满不透明度，不是半透明；本地 Tee 无冰壳、无蓝色调；地主标记与牌背同屏时不互相遮挡错位。

### 5.6 鼠标点选与跳跃确认

- 已判（快照＋日志）：`server.log` 中 `input step=0 seat=0 index=0 cards=1 selected=0` → `step=1 ... selected=1`（点中并抬起）→ `step=3 index=-1 selected=0 last_play_seat=0`（跳跃确认后清空选择）；确认行 `input confirm seat=0 last_play_seat=0 cards=7H selected=0 tick=1275`。
- 抬起量的实测（**旧布局**）：`HAND_Y - HAND_SELECTED_LIFT = 200 - 26 = 174`，脚本在逐步骤历史快照中找到 `card-face` 行落在 `y=174`，输出 `NOTE lifted card observed at y=174 in 4 snapshot(s)`。常量见 `presentation.h:196-201`，偏移计算见 `presentation.cpp:153-160`。两行布局下该值已变为 `150 - 26 = 124`，`check_projection.py` 的 `expected_lift` 随之为 124，故上述 `y=174` 记录属旧布局证据。牌面识别已改为按 skin，历史 CSV 里的 `name` 列在本轮起恒为空。
- **跨视角几何证据**（比"三视角牌名相等"更强）：`projection-viewer1-t1278-step4.csv` 含 `played-card, id=40, seat=0, relativeSeat=2, x=-583, y=-110, 7H, ddz1_7h`；`projection-viewer2-t1282-step0.csv` 含 `played-card, id=40, seat=0, relativeSeat=1, x=-63, y=-110, 7H, ddz1_7h`。同一 `id`、同一牌 `7H`、同一 `seat=0`，但 x 相差 520，恰为 `OTHER_RIGHT_X - OTHER_LEFT_X = 260 - (-260)`。这证明公共出牌区按各观察者的相对座位重新定位，而非广播同一坐标。
- 依据：`HandleDirectInput`（`gamemodes/doudizhu.cpp:1498-1586`）里 `FirePressed` 先做按钮命中测试、再做手牌命中测试（`:1543-1554`），`JumpPressed` 走 `ApplyInputAction`（`:1581-1582`），按钮命中优先于手牌。`Play` 按钮分支提交**全部已选牌**，故驱动端必须点选该响应的每一张。公共牌几何见 `CLayout::TableCardOffset`（`presentation.cpp:171-188`），其 x 起点含 `Side = RelativeSeat == 1 ? OTHER_RIGHT_X : OTHER_LEFT_X`（`:183`）。
- 待判（像素）：点击自己的一张手牌，该牌向上抬起并保持；按跳跃键后该牌从手牌消失、出现在公共出牌区，且另外两个客户端的截图里也出现同一张牌。截图 `observer-a-selected.png`、`observer-a-after-confirm.png`、`observer-b-after-confirm.png`。
- 已覆盖（2026-12-11 时序修复后）：单人模式下跳跃确认已由实跑覆盖，4 次 `input confirm` 均 `last_play_seat=0`，无 `rejected`、无 `selected cards cannot be played`；修复机制与完整统计见第 6.4 节。仍未覆盖的是客户端像素，见第 1.2 节。

## 6. 单人补位模式验证（2026-12-11）

### 6.1 目的与实现

`sv_ddz_bots` 是产品开关（`src/engine/shared/config_variables.h:498`，默认 0），不是验收脚手架：它在 LOBBY 中把空座填成服务端驱动的座位，使一个真人即可开一局。填充限于 `ESessionState::LOBBY`、要求至少有一个真人座位、且 `sv_ddz_test_auto` 关闭，因此不会与验收驱动争同一座位（`gamemodes/doudizhu.cpp:272-297`）。真人连接时优先顶替 bot 座位（`OnPlayerConnect`，`gamemodes/doudizhu.cpp:733`）。

`BeginBidding` 早期版本按 `m_ClientId >= 0 && m_Connected` 判断座位是否有效。bot 座位没有 client id，会被判为无效并拒绝进入叫分；该判断已改为 `SeatOccupied(Seat)`，由单元测试 `BotSeatCountsAsOccupied` 守住。

### 6.2 实测结果（时序修复前）

配置 `bohrium/doudizhu_m1/server_solo.cfg`，1 个客户端，运行 43 秒。日志 `bohrium/doudizhu_m1/server-solo.log` 统计：

| 统计项 | 值 |
|---|---|
| `seat assigned` | 1（`client_id=0 seat=0`） |
| `bot seated` | 2（`seat=1`、`seat=2`） |
| `bot action` | 17 |
| rejected | 0 |
| `input step` | 18 |
| `input confirm` | 0 |
| `auto action` | 0 |

`bot action` 行覆盖 `state=bidding`、`robbing`、`reveal`、`playing` 四个状态，即会话确实推进过叫分、抢地主、明牌与出牌。`sv_ddz_test_auto` 全程未参与，故 `auto action` 为 0 属预期。

### 6.3 `input confirm=0` 的成因（已修复）

该运行同时打开了 `sv_ddz_test_input`。实测显示 `input step` 始终只走到 `step=0`、`step=1`，随后被重置为 `step=0`：

```text
input step=0 seat=0 client_id=0 index=7 cards=1 selected=3 last_play_seat=2
input step=1 seat=0 client_id=0 index=7 cards=1 selected=4 last_play_seat=2
input step=0 seat=0 client_id=0 index=11 cards=1 selected=4 last_play_seat=2
```

原因在脚手架自身的时序，不在产品逻辑：`DriveInputForTest` 的 `STEP_COOLDOWN = 6`（`gamemodes/doudizhu.cpp:492`），每张牌三步，单张响应共 18 tick 才走到跳跃确认帧，而该函数原先在 `m_Session.ActingSeat() != SEAT` 时立即丢弃半成品序列。bot 的冷却使两个 bot 座位在同一回合内很快出手；座位 0 的序列一旦被 bot 抢走回合，即在 `step=0/1` 处被清空。

### 6.4 修复方式与修复后实测

**修复**（同日，仅 `DriveInputForTest`）：换人时**暂停而非丢弃**序列，`m_TestInputStep`、`m_TestInputCardCount`、`m_aTestInputCards` 与已选牌全部保留；轮回到座位 0 时，先用 `EvaluatePlay(已选牌)` 与 `CanFollow(Play, m_Session.LastPlay())` 校验这组牌对**当前**桌面是否仍合法（`rules.cpp:50`、`:56`、`:357-364`，`CanFollow` 对新一轮首出的无效 `Previous` 返回 true），不合法则清掉选中标记并从选牌阶段重来，并打 `input resume dropped` 日志。bot 的 20 tick 冷却未改动，它是产品节奏。

**修复后实测**（`tools/doudizhu/solo_input_probe.ps1`，1 个客户端，运行 70 秒）：

| 统计项 | 修复前 | 修复后 |
|---|---|---|
| `input step` | 18 | 48 |
| `input confirm` | 0 | **4** |
| `input resume dropped` | 不适用 | 13 |
| rejected | 0 | 0 |
| `selected cards cannot be played` | — | 0 |
| `bot action` | 17 | 45 |
| `bot rejected` | 0 | 0 |
| `invalid header` / `failed to load map` | 0 | 0 |

4 次确认的原始日志：

```text
input confirm seat=0 last_play_seat=0 cards=BJ selected=0 tick=495
input confirm seat=0 last_play_seat=0 cards=3C selected=0 tick=551
input confirm seat=0 last_play_seat=0 cards=RJ selected=0 tick=748
input confirm seat=0 last_play_seat=0 cards=3D selected=0 tick=804
```

`last_play_seat=0` 表示牌确实由座位 0 打出；四次牌面各不相同且间隔跨多个回合，说明不是同一序列的重复记录。`resume dropped=13` 与 `input confirm=4` 同时存在，证明合法性校验在起作用：有 13 次续跑因 bot 出牌而失效并被清掉重来，但最终仍完成 4 次确认，且全程 `rejected=0`、`selected cards cannot be played=0`，没有产生非法出牌。

这补齐了第 5.6 节末条所列的缺口：跳跃确认现在在新地图与新布局下都由实跑覆盖，判据是服务端真实输入路径的日志，而非单元测试推断。仍未覆盖的是**客户端像素**（第 1.2 节）。

### 6.5 第三轮与第四轮复跑（含 AI 思考门控）

AI 思考门控与座位开关上线后重跑同一探针（`tools/doudizhu/solo_input_probe.ps1 -RunSeconds 120`，1 个客户端，产品配置 `server_solo.cfg`，`sv_ddz_test_*` 仅 `input 1`）：

| 统计项 | 值 |
|---|---|
| `seat assigned` | 1 |
| `bot seated` | 2 |
| `bot action` | 39 |
| `bot rejected` | 0 |
| `input step` | 69 |
| `input confirm` | 15 |
| `input resume dropped` | 0 |
| `rejected` | 0 |
| `selected cards cannot be played` | 0 |
| `invalid header` | 0 |
| `failed to load map` | 0 |

其中 **39 条 `bot action` 全部为 `think_ticks=50`**，逐条核对无其它取值，证明 1 秒思考在真实链路上生效而不只是纯函数测试。`resume dropped` 为 0 是因为 bot 不再抢在下一帧出手，座位 0 的输入序列不再被中途打断；`input confirm` 由上一轮的 4 升至 15，判据仍为 `> 0` 且无非法出牌。地图 sha256 当时为 `1ac319a1dd4f60c2be3be157edf94a9b1c2d19f5b8aa615d2f36c30cb330872b`（空桌底图），无 `invalid header` 与 `failed to load map`。

第四轮（地图装饰与第二局修复后）以 `-RunSeconds 90` 重跑，同一份探针、同一份产品配置：

| 统计项 | 值 |
|---|---|
| `seat assigned` | 1 |
| `bot seated` | 2 |
| `bot action` | 24 |
| `bot rejected` | 0 |
| `input step` | 38 |
| `input confirm` | 8 |
| `input resume dropped` | 0 |
| `rejected` | 0 |
| `selected cards cannot be played` | 0 |
| `invalid header` | 0 |
| `failed to load map` | 0 |

24 条 `bot action` 全部 `think_ticks=50`。地图 sha256 已换为 `71588b07837c77acc891ec8db673c25844ac3a156b12b9b0d83492d01aa5df2b`（12328 字节、556 quads），加载日志无解析错误，说明带背景 quad 层的地图能被引擎正常读入。探针只驱动座位 0 的输入、手动控制其余座位由 bot 接管，因此它不能验证第二局按 Ready 的行为，也不能证明装饰的实际观感。

`bot toggle` 计数为 0：探针不使用鼠标点击座位开关，该功能仅由单元测试覆盖（`LobbyOffersSeatSwitches`、`SeatSwitchHitTest`），其视觉位置需在用户桌面复核。

第五轮（资源房间代码落盘后）以同样的 `-RunSeconds 90` 再跑一次，`solo_input_probe.ps1` 已显式覆写 `sv_ddz_resource_room 0`，因此仍走旧的直接入座路径，用于确认大厅分支没有破坏原有入座与出牌：

| 统计项 | 值 |
|---|---|
| `seat assigned` | 1 |
| `bot seated` | 2 |
| `bot action` | 27 |
| `bot rejected` | 0 |
| `input step` | 49 |
| `input confirm` | 10 |
| `input resume dropped` | 0 |
| `rejected` | 0 |
| `selected cards cannot be played` | 0 |
| `invalid header` | 0 |
| `failed to load map` | 0 |

27 条 `bot action` 全部 `think_ticks=50`，`resume dropped` 回落到 0，日志唯一一条 `E` 行是探针未带 `myServerconfig.cfg` 导致的 `failed to open 'myServerconfig.cfg'`，与牌局无关。**该探针不开资源房间，因此不覆盖 `SKINS`/`JOIN`/`EXIT` 的点击路径**；后者的运行期证据只有 `run-m1.ps1` 在交互式桌面的实测。

### 6.6 未覆盖

- 新地图与新布局下的三客户端六项判据：未复跑。
- 客户端像素：仍受第 1.2 节门槛阻塞。
- bot 的出牌强度与多样性：只保证合法性（第二至第四轮探针均未被拒绝），未做策略评估；50 tick 思考只影响节奏，不影响选牌质量。

## 7. 当前原型的已知缺口

以下缺口不影响已判定的成立，但会在像素复核或后续里程碑中暴露。

- **牌面与按钮材质已全量生成（73 个）**：`tools/doudizhu/generate_assets.py --all` 在 `build-client/data/skins/ddz1_*.png` 下生成 52 张花色牌加 `ddz1_jb`、`ddz1_jr`，连同 `ddz1_back`、空框 `ddz1_button`，以及 17 个带字按钮 `ddz1_button_<label>`（`ready`、`bid1`、`bid2`、`bid3`、`nobid`、`rob`、`norob`、`show`、`noshow`、`double`、`play`、`pass`，第三轮追加的 `ai`、`human`，以及第五轮追加的 `skins`、`join`、`exit`），共 **73** 个文件；实测输出 `generated 73 skin files`，三客户端经 `storage.cfg` 的 `add_path` 共用同一目录。**材质齐备只消除了"客户端回退 `default` 皮肤"与"按钮无文字"这两种失败模式，不等于内容在屏幕上可读**；可读性仍受截图门槛阻塞，须交互式桌面复核。
- **资源准备房间（第五轮）**：`sv_ddz_resource_room` 默认 **0**，两份本地 cfg 均设 1。开启后客户端进服先进入大厅而**不占座**，必须用鼠标点 `SKINS` 打开一个 15 列×5 行、逐项渲染 Tee 的网格，里面一次性列出全部 **73** 项皮肤（52 张花色牌、`jb`/`jr`、牌背、空框按钮、17 个带字按钮）；点 `EXIT` 回大厅，点 `JOIN` 占座位。`CResourceRoom` 只存一个 `bool m_aSkinRoom[MAX_CLIENTS]` 数组，`OnReset` 与 `OnPlayerDisconnect` 都会清状态，房间不读写 `m_Session`。资源项通过 `CVisualId::ResourceSlot` **复用现有槽位**（`OwnCard`、`PlayedCard`、`Button(0/1)`、`Hint`、`SeatToggle`、`Avatar`、`OpponentBack`），`COUNT` 仍为 **112**，不新增 net object、不动真实 client id；只有 `InSkinRoom` 的那个观察者 `Snap` 时走 `BuildResourceProjection`，其他观察者与 demo 完全不受影响。`run-m1.ps1` 的点击序列（从中心 `Move-Relative 96 90` 点 `SKINS` → 截图 → 回中心后 `Move-Relative 192 90` 点 `EXIT` → 回中心后 `Move-Relative 96 90` 点 `JOIN`）依赖 `inp_mousesens = 100` 下鼠标增量 1:1 映射到 `m_aMousePos`。注意 `CLayout::ButtonOffset` 里 `Center = 1`、`BUTTON_SPACING = 96`：槽位 2 的中心是 (96, 90)、槽位 3 是 (192, 90)，命中半径 42 小于半间距 48，所以光标必须落在中心附近，卡在两个槽位中间（x = 48 或 144）会两边都不命中。**该功能目前只有 7 项单元测试与几何推导证据，客户端像素与真实点击手感未经本环境验收**，网格的观感与“只有自己能看到”这一点需在用户桌面确认。
- **手牌已可全部显示与命中（2026-12-11 第四轮更新）**：`VISIBLE_HAND_CARDS = doudizhu::MAX_HAND_CARDS`（`gamemodes/doudizhu.cpp:53`），即 20 张全部投影、全部可点。布局为两行十列：`HAND_CARDS_PER_ROW = 10`、`HAND_STEP_X = 36.0f`、`HAND_ROW_STEP_Y = 56.0f`、`HAND_Y = 200.0f`、`HAND_SELECTED_LIFT = 26.0f`、`HAND_HIT_RADIUS = 22.0f`（`presentation.h` 的 `CLayout`），首行中心 `x = -(10-1)×36×0.5 = -162`，两行最远点距原点 $\sqrt{162^2+256^2} \approx 303$ 单位；`HandLayoutHasTwoRows` 与 `WholeLayoutIsInsideTheAimingRadius` 断言 20 个位置两两不同、均落在 360 半径内且行内 y 对齐。列距 36 小于命中直径 44，相邻命中圆重叠，故 `HitTestHandCard` 改为取最近者而非首个命中者。按钮行随之下移到 `BUTTON_Y = 90.0f`：与首行中心 `y = 200` 相距 110，大于 `HAND_HIT_RADIUS + BUTTON_HIT_RADIUS = 64`，按钮与手牌命中区不重叠。早期版本的 `PROTOTYPE_VISIBLE_HAND_CARDS = 6` 已删除，第 7 张起不可见、不可点的缺口不再存在。**移动的只有手牌、按钮、提示与桌面行**：本地 Tee 由相机锁在屏幕中心（`cl_dyncam 0`），世界坐标下移不会改变它在屏幕上的位置，因此 `OWN_Y` 保持 0。
- **对手与桌面行上移（第四轮）**：本地 Tee 固定在原点、渲染体 64 单位高，占 $y \in [-32, 32]$，旧桌面行 $y = -20$ 正好压在它身上。现取值 `OTHER_Y = -260`（原 -165）、`OTHER_LEFT_X/-RIGHT_X = ∓160`（原 ±220）、`TABLE_CENTER_Y = -100`（原 -20）、`DEAL_ORIGIN_Y = -100`、`SEAT_TOGGLE_OFFSET_Y = -56`。桌面行的可行区间由两个渲染体夹出：牌上边必须高于对手背牌第二行下边（$-154$）得 $y > -122$，牌下边必须高于 Tee 头顶（$-32$）得 $y < -64$，取中点 $-100$。`TableRowClearsTheLocalTee` 把这两个不等式写成断言；`WholeLayoutIsInsideTheAimingRadius` 验证座位开关 $\sqrt{160^2+316^2} \approx 354$ 等仍在 360 内。
- **虚拟 id 预算与逐观察者映射**：`CVisualId`（`presentation.h`）只定义**逻辑槽位**，不是网络 id：`OWN_CARDS = 20`、`PLAYED_CARDS = 20`、`BUTTONS = 4`、`HINTS = 1`、`SEAT_TOGGLES = MAX_SEATS - 1 = 3`、`AVATARS = MAX_SEATS = 4`、`OPPONENT_BACK_SLOTS = MAX_SEATS - 1 = 3`、`MAX_OPPONENT_BACKS = MAX_HAND_CARDS = 20`，故 `OPPONENT_BACKS = 60`、`COUNT = 20+20+4+1+3+4+60 = 112`，上限由 `static_assert(COUNT <= MAX_CLIENTS)` 守住。`SEAT_TOGGLES` 排在 `HINTS` 与 `AVATARS` 之间，因此 `Avatar()` 与 `OpponentBack()` 的基址已同步平移。网络 id 由 `BuildVisualIdMap` 逐观察者在 `[0, MAX_CLIENTS)` 内分配，跳过真实在线客户端 id 与观察者自己的 id；观察者集合不变时映射逐帧稳定，客户端的插值因此不会被打断。id 不足时尾部填 -1、`BuildProjection` 跳过；槽位顺序把交互对象放在对手背牌之前，所以先失去的是对手背牌，而不是手牌、桌面牌或按钮。`SeatSwitchSlotsAreDisjoint` 断言槽位两两不同。旧版"预算恰好用满 64"的缺口已不存在。
- **客户端版本限制**：两条拒绝路径。`OnPlayerConnect` 先在 `Server()->IsSixup(ClientId)` 为真时拒绝入座并回"doudizhu currently requires a DDNet 0.6 client."（`gamemodes/doudizhu.cpp:869-874`），故 0.7/sixup 客户端不可用；随后用 `ClientSupportsServerMaxClients` 检查（`:879-885`）——配置已改为 `sv_max_clients 128`，上限低于 128 的旧客户端（16/64 版）不满足该条件，被放入 `TEAM_SPECTATORS` 并收到"doudizhu needs a DDNet client that supports 128 players."，不占座，日志为 `client rejected, no 128 player support; client_id=`（`:883`）。`Snap` 开头（`:1600`）再检查一次并直接返回，防止重连或版本切换时向低上限客户端发送超出其 id 空间的虚拟图元。
- **Demo 隐私**：`SERVER_DEMO_CLIENT` 的快照路径 `ViewerSeat = -1`，只发公共牌与牌背；Demo 回放中看不到任何人的手牌。这是有意为之，不是缺陷。
- **聊天框与指令输入未被禁用**：本轮只拦截了 `HasUiFocus` 时的桌面交互，并未屏蔽聊天内容作为出牌通道。产品要求是"避免用指令或聊天框输入"，这一条在 M1 未实现，属 M2 范围。鼠标侧已按产品要求补齐：左键按住横滑可连续选牌，同一张牌在一次拖动中只翻转一次（实现见 [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md) 第 8 节）。
- **地图含背景 quad 装饰（第四轮）**：`data/maps/doudizhu.map` 仍以"内部全 AIR、四周 SOLID"的 100×100 game 层消除地形遮挡，并在此基础上增加一个**背景 quad 组**：组 0（层 0，`m_Image = -1` 纯色）画房间地板、墙面护板与踢脚线、三层柔和阴影、半轴 360×270 的木框与 344×254 金线、330×240 墨绿毛毡及内缝线与暖光池、8 颗黄铜铆钉、左右座垫（±160, −240）、桌外筹码和地板花色。全图 556 个 quad、84512 字节 quad 数据，文件 12328 字节。装饰层必须位于 game 层之前的组中，否则 `RENDERTYPE_BACKGROUND` 在遇到 game 层时 `return` 而不绘制它（`src/game/map/map_renderer.cpp:48-63`），且两组 offset/parallax 均为 0 才能与 `CLayout` 的世界坐标对齐。**仍无 MIDI 音乐，装饰观感也未经客户端像素验收**；出牌与洗牌发牌动画由服务端投影实现（见第 9 节），不依赖地图内部结构。
- **地图 sha256 依赖生成环境**：`tools/doudizhu/make_map.py` 按 `sys.byteorder` 写入整数，在其它字节序的架构上重新生成会得到逐字节不同、语义相同的文件。判定地图是否被加载应以日志中的 `maps/doudizhu.map sha256 is ...` 出现且无 `invalid header` 为准，不宜把某个固定 sha256 当作唯一凭据。

## 8. 失败时的排查顺序

1. 先看日志有无 `seat assigned`。单客户端模式（`server-solo.log`）应有一条；三客户端模式（`server.log`）应有三条。少于预期说明客户端没有全部连上，视觉问题无从谈起。
2. 单人模式若一直停在 LOBBY，检查 `sv_ddz_bots` 是否为 1，以及是否误开了 `sv_ddz_test_auto`（两者互斥，`FillBots` 会直接返回）。
3. 日志里搜 `No such command`，确认 `autoexec_client.cfg` 没有写不存在的变量。已知 `gfx_width`、`gfx_height` 在 DDNet 中不存在，正确名称只有 `gfx_screen_width`、`gfx_screen_height`，且仅纯全屏模式生效。
4. 牌面全是牌背或全是 `dummy`：检查 `build-client\data\skins\ddz1_*.png` 是否存在（应有 **73** 个，含 17 个带字按钮 `ddz1_button_<label>`），以及客户端是否真的从 `build-client\data` 读皮肤（看客户端日志的 `added path` 三行）。
5. 对手半透明：确认 `cl_show_others_alpha` 不小于 100，且服务端 `TEAM_SUPER` 分支生效；再确认 `OnCharacterSpawn` 中没有 `SetSolo(true)`。
6. 出现冰壳：确认 `OnCharacterSpawn` 中没有 `SetLiveFrozen(true)`，`DDNetCharacter::m_Flags` 为 0。
7. 只有牌背没有牌面：检查服务端是否把该观察者判为 `ViewerSeat < 0`（旁观或 Demo 路径会抑制私牌）。
8. 完全无投影对象：客户端要求同一个 id 在前后两帧快照中都是 CHARACTER、且 `PlayerInfo` 也连续两帧存在，才会渲染该 Tee；检查 `SnapPlayer`/`SnapCharacter` 抑制是否误杀。
9. 桌面被地形遮住：确认 `sv_map doudizhu`，不要用 `dm1`。角色被钉在 `TableOrigin()` 即 `(0,0)`（`doudizhu.h:22`），地形压在原点就会盖住整个桌面。
10. 有 PNG 但画面是黑的：属像素读取失败，日志应有 `Failed to create screenshot`。若既无 PNG 也无该日志，则是卡在 `WindowActive()`（`src/engine/client/backend_sdl.cpp:1542-1545`），换到交互式桌面重跑，不要尝试修改客户端。
11. 客户端连上但只能旁观、只收到一条提示：查 `sv_max_clients 128`。服务端日志特征为 `client rejected, no 128 player support; client_id=`（`gamemodes/doudizhu.cpp:883`），客户端收到 `doudizhu needs a DDNet client that supports 128 players.`。原因是该客户端的 `ClientSupportsServerMaxClients` 为 false（上限低于 128）。另一种提示 `doudizhu currently requires a DDNet 0.6 client.`（`:872`）则是 sixup 客户端，也同样不能入座。正确处理是换支持 128 的 DDNet 0.6 客户端；**未先向项目维护者确认前，不要自行把 `sv_max_clients` 降到 64**，那会连带要求压缩 `CVisualId::COUNT = 112`。
12. 倒计时条不动或完全不出现：按三条依次查。（a）窗口是否只写在 `ActingSeat` 上——`UpdateFreezeWindows` 先清零全部座位，再仅写行动座位；（b）`FreezeStart` 是否是**阶段起点**而非当前 tick，写成当前 tick 会让 `Max = FreezeEnd - FreezeStart` 与剩余时间同步缩短，进度恒为 1；（c）每一手牌续期是否仍走 `RestartDeadline`，若有新的 `m_Deadline` 直写绕过了它，阶段起点会滞后、窗口长度失准。另需确认 `jumpedTotal = 0`（客户端 `m_HasExtendedDisplayInfo` 的前提）与 `GAMEINFOFLAG2_NO_SKIN_CHANGE_FOR_FROZEN`（阻止冻结换皮）仍生效。
13. 出牌仍偏在某一侧：确认 `CLayout::TableCardOffset` 的签名是 `(Index, Count, float*, float*)`，不含 `RelativeSeat`。若仍带座位参数，说明签名回退，终点会重新贴回出牌者一侧。再查日志 `bot action` 的 `state=playing` 行与测试 `EveryPlayIsCentredOnTheTable`。
14. **三座齐备且全部就绪却停在 LOBBY**：这是第四轮修掉的卡死。成因是 `CTableSession::Ready()` 只在被按下的那次调用里检查全桌，而 `SetBot(Seat, true)` 会直接把座位标为就绪（`session.cpp:212-234`），不经过 `Ready()`；于是"AI→human→Ready→human→AI"之后，全桌条件已满足却再无人触发开局。修法：开局检查抽为 `TryStartFullTable()`（仅 LOBBY、逐座检查 `SeatOccupied && m_Ready` 才 `StartHand`），控制器在 `Tick()` 的 `FillBots()` 之后调 `StartHandWhenLobbyReady()`，成功时写日志 `lobby auto start; seat_count=%d`。排查时先搜这条日志；若日志无此条且桌面已满，说明 `m_Ready` 有座为 false（真人座需自己按 Ready）。
15. bot 仍然瞬发：在 `server.log` 搜 `think_ticks=`，正常全部为 50；出现 0、负数或缺失说明 `CBotThinkGate` 未被调用。若 `think_ticks=50` 但观感仍然瞬发，先确认客户端与服务端都没改 `sv_tick_speed`（默认 50，50 tick 即 1 秒），再看 `DriveBotSeat` 是否在 `Ready()` 之外还有一条直接出手的路径。
16. 点对手头顶按钮没反应，或刚关掉又被填回：先确认 `state=LOBBY`（出牌阶段不生成开关），再确认目标座位 `ClientInSeat < 0`（有真人时开关不生成）。若日志 `bot toggle` 已写入而下一帧又被填回，查 `FillBots` 是否遗漏了 `m_aBotChoice[Seat] == 0` 的跳过条件。
17. 手牌点不到或超出鼠标可达范围：核对 `HAND_Y = 200`、`HAND_ROW_STEP_Y = 56`、`HAND_STEP_X = 36`，第二行最远点应在 303 单位左右；再查客户端 `cl_mouse_max_distance`（默认 400）。若某个牌位永远点不到，先跑 `WholeLayoutIsInsideTheAimingRadius`，它会逐张校验 20 个位置。
18. **第二局只剩一个真人 + 两个 AI，按 Ready 却不开局**：这是第四轮修掉的第二个卡死。`EndHandToLobby()`（以及无人叫地主超限时的 `ResetToLobby()`）原本无条件写 `m_Ready = false`，连 bot 座位也清；而 `FillBots()` 对已是 bot 的座位 `continue`、`DriveBotSeat()` 的 LOBBY 分支是空操作，没有任何代码再把它们标为 ready。修法是把两处都改成 `m_aSeats[Seat].m_Ready = m_aSeats[Seat].m_Bot;`，语义是只有真人需要重新按 Ready。另外 `OnReset()` 必须调 `m_Session.SetBot(Seat, false)`，否则换地图后旧 bot 会带着 ready 残留。排查时看 `lobby auto start` 是否缺失、以及 `Seat(1)/Seat(2)` 的 `m_Ready`；回归测试为 `SecondHandStartsWithBotsWithoutRetoggling`，它显式叫三分而非依赖 `Delegate()`（后者在 BIDDING 固定不叫分，会撞 `MAX_REDEALS`）。
19. **点了 `SKINS` 没反应**：先查 `sv_ddz_resource_room` 是否为 1——为 0 时根本不存在大厅与资源房间，客户端直接入座；再查该客户端是否已入座，已入座时不走 `HandleLobbyInput`，资源按钮不存在也不应存在；再看服务端日志有无 `room enter; client_id=`。最后确认 `build-client\data\skins\ddz1_button_skins.png` 存在（缺失时按钮无文字但仍可点）。命中位置是 `ButtonOffset(2) = (96, 90)` 与 `ButtonOffset(3) = (192, 90)`，命中半径 42；光标卡在两个槽位中间（例如 x = 48 或 144）时到两个中心的距离都是 48，大于 42，会两边都不命中。
20. **点 `JOIN` 后仍在大厅、日志有 `join failed`**：`join failed; client_id=%d state=%s` 中的 `state` 是会话阶段。非 `LOBBY` 说明这局还在进行，必须等下一手；为 `LOBBY` 却仍失败说明三个座位都被占满（含 bot），先把某个对手头顶的 `AI` 切成 `HUMAN` 再点 `JOIN`。入座成功的判据是日志 `seat assigned; client_id=%d seat=%d`。
21. **资源网格缺皮肤或显示成默认 Tee**：`build-client\data\skins\ddz1_*.png` 应有 **73** 个。清单与下标的对应由 `ResourceManifestCoversEveryTableSkin` 保证；若单测通过而客户端缺图，问题在客户端皮肤搜索路径（看客户端日志的 `added path`），不在服务端。网格横向超出 360 瞄准半径属正常设计，资源项不需要命中，只有 `JOIN`/`EXIT` 需要点。

## 9. 结论

M1 在代码、联机与服务端投影三个层面已验证：**80 项**单元测试全绿（第五轮 7 项、第四轮 3 项、第三轮 7 项、第二轮 7 项）；专属地图被引擎实际加载（sha256 与无错误的加载日志均为正面证据，现为带背景 quad 装饰的 12328 字节 / 556 quads）；单人模式下服务端补满两个座位，会话从 lobby 推进到 playing，探针中全部 bot 动作均带 `think_ticks=50` 且无拒绝；三客户端在旧配置下入座、窗口创建均经实测；四轮呈现层改造在服务端快照与单元测试层面成立：名称与武器清空、提示 Tee、freeze 倒计时窗口、出牌与洗牌发牌动画、逐观察者 id 映射、128 人上限、中央出牌行、AI 思考门控、座位开关，以及第二局"一个真人 + 两个 AI 按 Ready 即可开局"；第五轮再加资源准备房间（逐观察者 73 项皮肤网格、复用槽位、真实 client id 不变）。**客户端像素仍未经本实验环境验收**，见第 1.2 节。

六项判据中，①–⑤ 在服务端快照层面全部 PASS，`check_projection.py` 曾对旧配置退出码 0，其证据全部来自旧 `sv_map dm1` 与 6 张可见手牌布局；新地图与 20 张两行布局引入了新的几何，①–⑤ 尚未在新条件下复跑。第 ⑥ 项已在**新地图与新布局下**由单人实跑重新覆盖：时序修复后 4 次 `input confirm` 均 `last_play_seat=0`，无 `rejected`、无非法选中，详见第 6.4 节；第三轮复跑为 15 次 `input confirm`、0 次 `rejected`，见第 6.5 节。

**客户端像素渲染在本环境不可验证**：命令进程运行在私有 `exebox-*` 桌面，客户端窗口拿不到 `SDL_WINDOW_INPUT_FOCUS`，截图在 `WindowActive()` 门槛处静默返回（`src/engine/client/graphics_threaded.cpp:706`），且该门槛位于客户端源码，修复它违反"只改服务端"约束。

因此本文不宣称"六项视觉验收通过"，只宣称"六项判据在服务端快照层面通过，其中第 ⑥ 项已在新条件下复验"。像素级复核的方法已在第 5 节逐项给出：在交互式桌面执行第 0 节一条命令，把 `m1-run-report.txt` 与 `observer-*.png` 交回即可完成。出牌（12 tick 从出牌者座位插值到按张数居中的 `TABLE_CENTER_Y = -100` 行）与洗牌发牌动画（前 25 tick 洗牌、其后逐张 2 tick 起飞、10 tick 飞行）都已实现并由单元测试与服务端投影验证，属已交付内容；背景 quad 装饰（地板、墙面、牌桌、座垫、筹码）也已写入地图，但只经离线几何核对，无客户端像素证据；资源准备房间的网格观感、按钮可读性与真实点击手感同样待用户桌面复核。尚未实现的只剩 MIDI 音乐与更精细的桌面美术，属 M3/M4 范围。
