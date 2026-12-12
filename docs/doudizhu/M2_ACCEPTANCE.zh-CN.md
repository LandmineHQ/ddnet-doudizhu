# 斗地主 M2（三区域）验收记录

> 本文记录三区域版本**已经实测到的证据**与**尚未覆盖的部分**，不是"M2 需求全部完成"的声明。凡标注"实测"的条目都有本机命令输出或 run 目录文件支撑；凡未标注的，均为源码阅读或单元测试推导，不能当作客户端行为证据。
>
> 基线：工作树 `doudizhu-master`，跟踪 `origin/master` 的 `a5bc19b55ce06fb1192b537b14dfe9f3c9390982`，其上叠加未提交的服务端改动。未提交、未推送。
> 约束：只改服务端、`tools/`、`data/maps/` 与文档；`src/game/client`、`src/engine/client`、`datasrc/network.py` 的 `git diff` 为空，未新增 net object。

## 1. 当前流程与区域

一张地图承载三个互不重叠的世界区域（`src/game/server/doudizhu/regions.h`）：

| 区域 | 原点 | 内容 |
| --- | --- | --- |
| 资源加载房 | `(-4096, 0)` | `LOAD` 按钮 + 76 项资源网格 |
| 大厅 | `(0, 0)` | 缩略牌桌、三个座位、`JOIN`/`SPECTATE`、AI/HUMAN 开关 |
| 正式牌桌 | `(4096, 0)` | 手牌、桌面出牌行、`PLAY`/`PASS` 等按钮、旁观 `LEAVE` |

流程：连接 → 资源房（点 `LOAD`，76 项逐个出现，全部落位后自动进大厅）→ 大厅（`JOIN` 入座或 `SPECTATE` 旁观）→ 牌桌；对局结束或被 kill 的真人回大厅重生点。加载状态按连接保存，重生与地图重置不清空，断线才清除。

### 1.1 资源清单

`src/game/server/doudizhu/resources.cpp` 的 `CResourceTable` 固定 76 项，顺序为：4 种花色 × 13 点数的 52 张牌面（花色主序 s、h、c、d），`ddz1_jb`、`ddz1_jr`、`ddz1_back`、空框 `ddz1_button`，再按 `s_apButtonLabels` 追加 20 个带字按钮（`ready`、`bid1`…`pass`、`ai`、`human`、`skins`、`join`、`exit`、`load`、`spectate`、`leave`）。

- `RESOURCE_SKIN_COUNT = 76`、`RESOURCE_REVEAL_STEP_TICKS = 2`、`RESOURCE_ENTRY_FLIGHT_TICKS = 8`（`resources.h`）。
- `LOAD` 只在 `EResourcePhase::PENDING` 存在；一旦列表开始，按钮被撤下，`LOADING`/`READY` 阶段没有按钮（`doudizhu.cpp` 的 `UpdateLobbyProjectionInput`）。
- 显示节奏：第 $i$ 项在 `StartTick + i*2` 出现，飞行 8 tick 后落位；最后一项落位即整轮结束，服务端写 `resource load done` 并把客户端送到大厅。

### 1.2 名称规则

`RoleShowsName` 只给人物类角色名称：`avatar`、`lobby-avatar`、`chat-head`，加上唯一需要被读的提示 `hint`（`SPACE / CLICK`）。`card-face`、`card-back`、`played-card`、`button`、`resource-skin` 的名称一律为空，避免名板压在牌面或按钮上。

空座位不是"漏了名字"：`RefreshSeatIdentity` 的末尾分支把无 client、非 bot 的座位处理为 free chair，`Identity.m_Valid = false`，投影里就是中性皮肤、无名称。因此检查器对人物名称只做单向断言（非人物角色不得带名）加"至少一个人物有名"，不把单个空名判为缺陷。

## 2. 地图

`data/maps/doudizhu.map`：

- 22,927 字节，352×100 tiles，1041 个 quad，SHA256 `a8843689dc7eada56a848ff53b8235dac71c880333ec903ad62823900131dd47`。
- 分区 quad：resource 94、lobby 355、table 592。房间矩形（tile 坐标）：resource `(10,1,85,98)`、lobby `(138,1,213,98)`、table `(266,1,341,98)`。
- 生成器 `tools/doudizhu/make_map.py` 可确定性复现：在临时目录重新生成得到同一 SHA256、同一 quad 统计与房间矩形。

### 2.1 tile layer 字段顺序修正

`CMapItemLayerTilemap` 的继承链是 `v2`（15 个 int）→ `v3Teeworlds`（`m_aName[3]`）→ DDRace（`m_Tele`、`m_Speedup`、`m_Front`、`m_Switch`、`m_Tune`）。因此层名占用第 16–18 个 int，**位于五个物理索引之前**。早期生成器与校验器把名称写在末尾，`"Game"` 落进了 `m_Tele`，真实名字字段保持 `-1`（每字节 `0xFF-128`，即日志里的 11 个 `0x7F`）。生成器与校验器已按 `(… colorEnvOffset, image, data, name0..2, tele, speedup, front, switch, tune)` 解包，引擎加载不再出现 `unexpected name`。

## 3. 本轮修复的两个缺陷

### 3.1 按钮命中基准

`ViewerRelativeTarget` 原先把 `ClientOrigin(ClientId)` 传给 `CPlayer::CCameraInfo::ConvertTargetToWorld`，而该函数返回 `Position + …`，于是区域原点被折进结果：资源房里即 `x = -4096`，随后被 `MAX_AIM_DISTANCE = 360` 截断成与光标无关的方向，资源房与牌桌的所有按钮、AI 开关、手牌命中全部失效。

实测（`m2-aim-01` 日志）：

```text
大厅:   aim raw=(0,90) world=(0.0,90.0)   probe100y=(0.0,100.0)    hit=1
资源房: aim raw=(0,90) world=(-359.9,7.9) probe100y=(-4096.0,100.0) hit=-1
```

修复为传零向量，保留 zoom、deadzone、follow 变换而去掉区域偏移；修复后 `resource load start` 首次出现，`hit` 恢复正常。该诊断日志已从代码中删除。

### 3.2 探针的逐客户端点击状态

`DriveLobbyEntryForTest` 原先共用 `m_TestLobbyCooldown` / `m_TestLobbyStep`，循环里第一个客户端占住冷却，后面的客户端永远轮不到按键：`m2-flow-03` 中 client 1 有 450 条 lobby input 却始终停在资源房。

修复为 `m_aTestLobbyCooldown[MAX_CLIENTS]` / `m_aTestLobbyStep[MAX_CLIENTS]`，`OnReset`、`OnPlayerConnect`、`OnPlayerDisconnect` 分别清零对应客户端，函数内按 `ClientId` 取引用。这只影响验收脚手架（`sv_ddz_test_input`，默认 0），不改产品输入与座位规则。

`m2-flow-04` 实测：client 0 与 client 1 都完成 `resource load start` → `resource load done` → `region=lobby` → `seat assigned`（seat 0 与 seat 1）。此前 client 1 永久停在资源房的现象消失。

## 4. 验证矩阵

### 4.1 构建与单元测试

| 命令 | 结果 |
| --- | --- |
| `cmake --build build --target game-server testrunner --parallel 4` | 成功，`DDNet-Server.exe` 与 `testrunner.exe` 均链接通过 |
| `build/testrunner.exe --gtest_filter="*DouDizhu*"` | **83 / 83 通过**：Session 28、Cards 4、Rules 10、Presentation 41 |
| `python tools/doudizhu/test_check_projection.py` | **28 / 28 通过**（synthetic fixture，只验证检查器逻辑，不是真实 run） |
| `python tools/doudizhu/check_skins.py --skins build-client/data/skins` | `manifest 76 entries`，目录 76 个 `ddz1_*.png`，`skin directory matches the manifest` |
| `python tools/doudizhu/make_map.py --out <tmp>` | 重新生成得到同一 SHA256、1041 quads、三个房间矩形 |

### 4.2 服务端流程 runs

所有 run 目录在 `bohrium/doudizhu_m2/runs/`，每个 run 自带服务端日志、投影 dump 与客户端 stdout。

| run | 结果 |
| --- | --- |
| `m2-flow-01` | 两客户端均未连接（只写了 `ui_server_address`，不触发连接）。0 dump，检查器 exit=3（unverified）。 |
| `m2-flow-02` | 两客户端连上，但无人点 `LOAD`（命中缺陷未修）。2 dump，均为资源房。 |
| `m2-flow-03` | 修命中后：client 0 完成 LOAD 并入座 seat 0；client 1 因共享点击状态停在资源房。3 dump。检查器在修名称规则后 exit=0。 |
| `m2-flow-04` | 逐客户端状态隔离后：两客户端都 `resource load start` → `done` → `region=lobby` → 入座 seat 0 / seat 1。4 份最新 dump，检查器 **exit=0**，无 FAIL。 |
| `m2-aim-01` | 命中缺陷诊断 run：日志给出第 3.1 节两组数值。2 dump。 |
| `m2-bots-01` | `server_bots.cfg`（`sv_ddz_bots 1`、`sv_ddz_test_input 0`）。三座位 `bot seated`，真人连上并进资源房，但**无人点 LOAD**，故 `resource load start/done = 0`、`to lobby = 0`、`seat assigned = 0`、`bot action = 0`、`think_ticks=50 = 0`。1 份 214 B resource dump，检查器 exit=0 只说明该 dump 的按钮规则合法，**不能说明 AI 对局已验收**。 |

`m2-flow-04` 的 4 份最新 dump：

```text
projection-resource-client0.csv   6307 bytes   76 项齐全且顺序正确
projection-resource-client1.csv   6307 bytes   76 项齐全且顺序正确
projection-viewer0-client0.csv     362 bytes   3 个 avatar（本人 / 对手 / 空座）
projection-viewer1-client1.csv     435 bytes   3 个 avatar + READY 按钮
```

viewer 投影逐行核对（世界坐标，已加区域原点）：

```text
viewer0: (4096,0) relativeSeat=0 name=client-a | (4256,-260) relativeSeat=1 name=client-b | (3936,-260) relativeSeat=2 name=（空座）
viewer1: (4096,0) relativeSeat=0 name=client-b | (4256,-260) relativeSeat=1 name=（空座） | (3936,-260) relativeSeat=2 name=client-a | button ddz1_button_ready
```

### 4.3 检查器的覆盖缺口

`m2-flow-03` 与 `m2-flow-04` 都**没有 lobby dump 和 spectator dump**：

- 大厅被立即 `JOIN` 越过，flow 立刻变成 SEATED，dump 按 flow 命名只保留最后一份；
- 该配置下没有客户端进入旁观视图。

因此"大厅三名玩家与 JOIN/SPECTATE 按钮"与"旁观只见牌背、`LEAVE` 可退出"只有单元测试与几何推导支撑，**本轮没有真实 dump 证据**。检查器对缺失阶段输出 NOTE 而不是 PASS，这一点在退出码之外单独看 NOTE 才能发现。

`m2-flow-04` 中 seat 2 保持空位，因为 `server_regions.cfg` 的 `sv_ddz_test_auto 1` 会让 `FillBots` 直接返回；该 run 没有验证"一个真人 + 两个 AI 的自动开局"。

## 5. 未验证部分

以下条目**没有任何本轮证据**，不得在别处表述为已完成：

1. **客户端像素与鼠标手感**：交互入口 `bohrium/doudizhu_m2/run-m2.ps1` 在本环境返回 exit 3，原因见第 6 节。资源加载的观感、按钮是否好点、卡牌是否遮挡、出牌动画与洗牌发牌动画的视觉效果、旁观切换的观感，全部未经屏幕验证。
2. **AI 思考与代管**：`think_ticks=50`、`seat handoff`、`seat released`、结算后回大厅、第二局开局，在 `m2-bots-01` 中计数全为 0。这些行为只有单元测试覆盖。
3. **旁观视图**：无真实 dump。旁观者不应看到任何人的牌面、应能看到本回合公开出牌、`LEAVE` 应回到大厅，均为源码与单测结论。
4. **聊天身份投影**：`SnapChatHeads` 的实现是"先发身份快照、至少 2 tick 后再用该虚拟 id 发送消息"，用于让被隐藏的旁观者仍看到合理的发言者。这**不是丢包条件下的严格全序保证**；真实客户端的聊天气泡外观与顺序未验证。资源房阶段聊天槽被 76 个资源项借用，消息会等待，最长 15 秒过期。
5. **人数上限**：`sv_max_clients 128` 与逐观察者虚拟 id 映射是容量设计；实测规模是 2 个真实客户端（`m2-flow-04`）与 1 个真实客户端 + 3 个 AI 座位（`m2-bots-01`，未开局）。**不是 128 客户端压测**。
6. **地图观感**：三个房间的 quad 装饰只有生成器统计与几何检查，未在客户端屏幕上确认是否"不空旷"。

## 6. 交互式验收的环境边界

`bohrium/doudizhu_m2/run-m2.ps1` 会在启动前检查当前窗口是否位于会话输入桌面。本环境的实测结果：

```text
desktop check: thread=exebox-OZXMIZN2ME75RMUYZ5GQJOP5TN input=Default
ABORT: this window is not on the session input desktop; run the script from your own desktop session.
```

执行代理运行在合成桌面 `exebox-*` 上，不是输入桌面 `Default`，`SendInput`、`SetCursorPos`、`SetForegroundWindow` 均无法作用于客户端窗口，客户端自截图路径也被 `WindowActive()` 拦截（`src/engine/client/graphics_threaded.cpp:706`）。脚本因此以 exit 3 停止，未尝试绕过。

在本机登录桌面上自行验收：

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu
pwsh -NoProfile -File bohrium\doudizhu_m2\run-m2.ps1
# 两客户端：一个入座、一个旁观
pwsh -NoProfile -File bohrium\doudizhu_m2\run-m2.ps1 -Clients a,b
```

脚本会依次点击 `LOAD`（资源房 `(0, +90)`）、等 `resource load done` 与 `region=lobby`、点 `JOIN` 或 `SPECTATE`（`(0, +90)` / `(+96, +90)`）、按 `space` 表示 Ready；旁观时点 `LEAVE` 回大厅。截图来自客户端自身的 `f10` 输出，脚本不合成画面。

## 7. 复现命令

```powershell
cd D:\test\ddnet_edge_aim\ddnet_doudizhu

# 构建与单元测试
C:\Users\z1216\scoop\apps\cmake\current\bin\cmake.exe --build build --target game-server testrunner --parallel 4
build\testrunner.exe --gtest_filter="*DouDizhu*"

# 检查器自身的单元测试（synthetic）
python tools\doudizhu\test_check_projection.py

# 皮肤与地图
python tools\doudizhu\check_skins.py --skins build-client\data\skins
python tools\doudizhu\make_map.py --out data\maps\doudizhu.map --deploy build\data\maps build-client\data\maps

# 双客户端流程探针（服务端测试驱动接管点击）
pwsh -NoProfile -File tools\doudizhu\run_flow_probe.ps1 -RunSeconds 80 -RunName m2-flow-05
python tools\doudizhu\check_projection.py --dir bohrium\doudizhu_m2\runs\m2-flow-05 --stage auto
```

`check_projection.py` 的退出码：0 = 有 dump 且全部通过；1 = 至少一项 FAIL；2 = run 目录不存在；3 = 没有任何 dump 匹配所请求的阶段（unverified）。**exit=0 不等于六项需求全部验收**，缺失阶段只是 NOTE。

## 8. 与此前文档的关系

- [PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md) 与 [M1_ACCEPTANCE.zh-CN.md](M1_ACCEPTANCE.zh-CN.md) 保留为第二至第五轮的改造记录，其中的 73 项皮肤、`SKINS`/`EXIT`、全员空名、112 个虚拟 id、旧地图 SHA 与 556 quad 均已被本文描述的版本取代。
- [IMPLEMENTATION_PLAN.zh-CN.md](IMPLEMENTATION_PLAN.zh-CN.md) 是方案设计稿，其第 3 节的客户端能力边界与第 13 节的产品决策仍然有效，但流程与房间划分以本文为准。

此前一次完整测试运行中 `Net.Ipv4AndIpv6Work` 失败（`src/test/net_test.cpp:40-41`，UDP 回环超时，492/493），与本轮改动无关；本轮未复跑该用例，故不给出新结论。
