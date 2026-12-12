# DDNet 服务端斗地主：实现方案

> 状态：设计稿 + M0 已落地、M1 已实现。规则引擎、会话状态机与呈现层代码已编译并通过 46 项单元测试；三端联机与座位分配已实测；M1 六项判据已在服务端投影层面全部通过（①–⑤ 由快照值判定，⑥ 由真实输入路径日志与逐步骤快照判定）；客户端像素渲染因截图门槛 `WindowActive()`（`src/engine/client/graphics_threaded.cpp:706`）在本环境不可验证，详见 `M1_ACCEPTANCE.zh-CN.md`。
> 产品决策：四项已于 2026-12-10 由用户确认——牌面走 Tee 皮肤、叫分含抢地主/加倍/明牌、音乐用实时采样序列器且逐人可不同、人数预留 2/3/4 人桌与旁观。详见第 13 节。
> 证据等级：第 3 节的能力边界断言来自源码阅读，并已给出行号；第 11 节的 M0/M1 状态中，凡标注“实测”者均来自本机真实构建与运行日志，未标注者仍为设计目标。第 14 节集中记录实测到的与设计不符之处。
> 基线：`doudizhu-master`，跟踪 `origin/master`，提交 `a5bc19b55ce06fb1192b537b14dfe9f3c9390982`（2026-12-09）。
> 约束：只修改服务端逻辑，不修改客户端渲染、输入与网络协议；使用官方原版客户端。

## 1. 结论摘要

1. **可以做**：三桌镜像的以自我为中心牌桌、服务端权威牌局、鼠标选牌与跳跃确认、逐观察者的出牌与表情投影、眼朝向映射、原生音效、地图内嵌音乐素材、专属地图。
2. **最大的硬约束是牌面**：原版客户端没有“由服务端指定任意 PNG 的动态精灵”。动态可见的只有 Tee、武器、拾取物、激光、投射物等固定图元；地图内嵌图像只能作为静态图层，无法按观察者变化。可行路径是把每张牌做成一个**专用 Tee 皮肤**，用虚拟玩家逐观察者发送；这要求客户端能加载该皮肤（一次性安装皮肤包，或把 `cl_skin_download_url` 指向自建源）。原版客户端默认不下载社区皮肤，服务端无法强制。
3. **MIDI 不是原生能力**：客户端只接受“播放第 N 个音效/地图音效”的事件，没有音高、音量、乐器、停止等参数。可行的是**采样序列器**：地图内存放音色采样与音符表，服务端按 tick 触发 `MapSoundWorld`/`MapSoundGlobal`。它是 20 ms 量化的近似，不是真正的 MIDI 合成；高质量背景乐仍应离线渲染为 Opus 循环。
4. **不需要客户端旋转/缩放**：地图中为每局准备三张相同的圆桌房间，每名玩家只看见自己那张桌，自己恒在下方，另外两人按相对座位投影到上左、上右。这样“A 看向 B，在 B 的视角中仍是 A 看向 B”是语义映射的自然结果，而不是反复旋转坐标。
5. **ID 预算按桌型分档**：三人桌为 3 名真人 + 54 张牌 + 3 张底牌 = 60 ≤ 63，可在 64 槽客户端运行；四人桌为 4 + 54 + 3 = 61，仍在限内，但若为明牌展示或动画再加专用槽就会顶到 64。牌 ID 是逐快照的虚拟 ID，不占全局实体，因此多桌并存只受每个观察者 64 槽约束，不受实体总数限制。vanilla 16 槽客户端不支持，需明确拒绝或降级。

## 2. 工作树与基线

```text
d:/test/ddnet_edge_aim/ddnet            原工作区，分支 edge-aim-20.2.1，保持不动
d:/test/ddnet_edge_aim/ddnet_doudizhu   新工作树，分支 doudizhu-master
```

新工作树由 `origin/master` 创建，未复用 `edge-aim-20.2.1`。原仓库的 `edge-aim` 改动不属于本方案基线。

## 3. 客户端能力边界（源码依据）

### 3.1 动态图元

- 服务端可逐观察者发送的原生图元只有 `CNetObj_Character`、`CNetObj_Pickup`、`CNetObj_Laser`、`CNetObj_Projectile`、`CNetObj_Flag` 等，见 `src/game/server/gameworld.h:26` 的实体类型枚举。
- `CItems::RenderPickup` 把 subtype 夹到武器范围并只使用内置贴图；`RenderPlayer` 把 Tee 尺寸强制为 64（`src/game/client/components/players.cpp:587` 附近）。这些图元都没有 UV、尺寸或“地图图像编号”字段。
- 因此“给每张牌指定一张地图内 PNG 并让它动起来”在原版客户端上不成立。地图图像（`CMapItemImage`、`CQuad`）只能绘制静态图层，且对所有客户端相同，不能承载私密手牌。

### 3.2 Tee 皮肤作为动态牌面

**社区皮肤调查（2026-12-10 实测）**：未找到现成的成套扑克牌 Tee 皮肤，牌面需自制。

- DDNet 官方皮肤索引 `https://ddnet.org/skins/skin/` 共 1005 个 PNG。
- DDNet 社区皮肤索引 `https://ddnet.org/skins/skin/community/` 共 2176 个 PNG。
- `TeeworldsDB/skins` 仓库（GitHub API 递归列举，`truncated=false`）共 2950 个 PNG。
- 三个来源合计约 6100 个皮肤，按 `card|poker|ace|spade|heart|diamond|club|joker|deck|tarot` 检索仅有零散命中。已下载 `diamond.png` 与 `jack.png` 看图确认：前者为钻石球、后者为骷髅头，均非扑克牌；`Joker.png`、`pokerchip.png` 等同理属单张主题皮肤。
- teedata.net 未能完成检索：页面为 JS 渲染，`/api/skin` 返回 404。故本结论限于“上述三个可列举来源中未找到”，不声称全网不存在。

因此 `tools/doudizhu/generate_assets.py` 必须生成全套牌面皮肤，不复用现成资源；命名直接采用牌面语义（见 8.2 节），使服务端日志、调试输出与皮肤文件名三者一致，省去额外映射表。

- 0.6 的 `CNetObj_ClientInfo` 只携带皮肤名，不携带像素；客户端按名字加载本地皮肤，未知名字可按 `cl_skin_download_url` 下载，缓存到 `downloadedskins/`，单文件上限 10 MiB（`src/game/client/components/skins.cpp:996` 起）。
- 默认 `cl_download_skins=1`，但 `cl_download_community_skins=0`（`src/engine/shared/config_variables.h:162-166`）。服务端不能指定下载源；只有客户端自己把 URL 指向自建源，或预先安装皮肤包，才能保证牌面可见。
- 皮肤的身体绘制为 64×64 的方形，脚、手、眼睛、描边分别绘制（`src/game/client/render.cpp:275` 起）。牌面必须把花色与点数压缩进这个方形，或在手牌重叠时只露出左上角信息。标准 2.5:3.5 的牌形不能直接得到，需在美术上折中；这是 M1 原型必须确认的门槛。
- 0.7 (`sixup`) 使用本地 `skins7` 分部件 JSON，没有等价的按名下载通道。首版只支持 0.6 协议连接；0.7 客户端若强制 sixup，将看不到牌面，应显示牌背并在 MOTD 说明。

### 3.2.1 为什么不能用地图内嵌皮肤

用户于 2026-12-10 提出：Teeworlds 有地图内嵌皮肤的玩法（如感染模式），因此牌面或许也能随地图分发。这个方向已逐条核实，结论是不成立——地图确实能携带 PNG，但没有把 PNG 指定给某个角色的通道。

- **地图物品类型里没有皮肤类型**。`src/game/mapitems.h:25-38` 的完整枚举只有 `VERSION`、`INFO`、`IMAGE`、`ENVELOPE`、`GROUP`、`LAYER`、`ENVPOINTS`、`SOUND` 七项；全树检索 `CMapItemSkin` 与 `MAPITEMTYPE_SKIN` 零命中。
- **皮肤只能按名字从本地磁盘加载**。`CSkins::LoadSkinData(const char *pName, CSkinLoadData &Data)`（`src/game/client/components/skins.cpp:289`）的签名只有名字与输出缓冲，没有“从内存或地图数据加载”的参数；`skins.h:310-311` 也只有 `LoadSkinData` 与 `LoadSkinFinish` 两个入口。未知名字走 `CSkinDownloadJob` 的 HTTP 下载后写本地缓存，这条路仍是“客户端主动取 PNG 文件”，不是“地图提供像素”。
- **Tee 渲染只接受 `CTeeRenderInfo`**。`CRenderTools::RenderTee`（`src/game/client/render.cpp:256-265`）按 sixup 与否分流到 `RenderTee7` 与 `RenderTee6`（后者见 `render.cpp:494`），入参中没有任何地图图像编号。

因此应严格区分三件事：地图能携带 PNG（`CMapItemImage`，成立）；该 PNG 能被指定为某个角色的皮肤（不成立，无代码路径）；该指定还能逐观察者不同（更不成立）。感染模式地图里的“内置皮肤”只可能绕开其中某条：常见做法是修改客户端（自定义协议或多一条渲染分支），或改用静态 quad 贴在使用位置假装成角色——后者不需要改客户端，但无法随观察者变化，也无法做手牌。两种做法都不在“原版客户端 + 只改服务端”的约束内。

地图内嵌图像在本方案中仍承担重要职责，只是职责不同：桌面、木边、按钮、牌桌标记、规则帮助图、牌面图鉴等**对所有客户端相同的静态美术**（见 9.2 节）。它不是被弃用，而是承担不了私密手牌。

### 3.3 逐观察者快照

- `CGameContext::OnSnap` 依次调用 controller `Snap`、每个 `CPlayer::Snap`、`m_World.Snap(ClientId)`（`src/game/server/gamecontext.cpp:4674` 起）。所有位置、朝向、表情都可按 `SnappingClient` 不同而不同。
- `CPlayer::Snap` 与 `CCharacter::Snap` 都会调用 `Server()->Translate` 做 ID 翻译；`CNetMsg_Sv_Emoticon` 也会按接收者翻译发送者 ID（`src/engine/server.h:215`）。
- `CCharacter::Snap` 默认会因 `NetworkClipped` 丢掉视野外的角色。呈现层不能依赖角色自己的世界坐标做裁剪，必须用“投影后的位置”判断，或在牌桌模式下显式发送。

### 3.4 音频

- 服务端已有 `CreateSound`（世界音效，带客户端掩码）与 `CreateSoundGlobal`（全局音效）。地图音效事件 `CNetEvent_MapSoundWorld` 与消息 `CNetMsg_Sv_MapSoundGlobal` 在协议中存在，但 `CGameContext` 目前没有对应的创建函数，需要新增服务端 helper（`src/game/server/gamecontext.cpp:477` 附近可对照实现）。
- 地图音效在协议中按索引引用，采样以 Opus 编码嵌入地图，最多 64 个（`MAX_MAPSOUNDS`，`src/game/mapitems.h:252`）；没有音高、音量、循环开关或停止句柄跨网络传输。客户端 `CMapSounds::Play/PlayAt` 会静默拒绝越界 ID。
- 逐人播放是可行的：`Sv_MapSoundGlobal` 是定向网络消息，只有 `m_SoundId` 一个字段（`datasrc/network.py:629-631`），经 `Server()->SendPackMsg(&Msg, Flags, Target)` 发给指定 ClientId 即只对该人生效；客户端处理在 `src/game/client/gameclient.cpp:1228-1235`。现成的 `CGameContext::CreateSoundGlobal(Sound, Target)`（`src/game/server/gamecontext.cpp:492-509`）就是同模式范例，`Target != -1` 时会加 `MSGFLAG_NORECORD`，因此逐人音效默认不进 Demo。
- 世界定位版是 `CNetEvent_MapSoundWorld`（`datasrc/network.py:403-405`），走客户端掩码 `CClientMask`，可对每个观察者选不同 SoundId 并带位置衰减。
- 地图音源（`CSoundSource`）是地图作者放置的循环/一次性音源，按回合时间播放，服务端不能逐客户端启停。因此它适合固定环境音，不适合按牌局状态切换的音乐。

### 3.5 交互输入

- 服务端能从 `CPlayer::OnDirectInput` / `CCharacter::OnDirectInput` 拿到 `m_LatestInput`，包括 `m_TargetX/Y`（世界坐标下的鼠标目标）、`m_Fire`、`m_Jump`、`m_Hook`、`m_WantedWeapon`、`m_NextWeapon`、`m_PrevWeapon`（`src/game/server/entities/character.cpp:750` 起）。这些足够实现“指向—选择—确认”，不需要聊天框或控制台。
- 牌桌模式下必须在角色消费输入前截获并清除游戏动作，否则会触发射击、锤击、跳跃物理。建议在 `CCharacter::OnDirectInput` 增加牌桌分支：复制输入到 UI 状态后直接返回，不进入 `HandleWeaponSwitch` / `FireWeapon`，也不写入 `m_Input`。
- 本地玩家的眼朝向由客户端自己的鼠标决定，服务端改 `m_TargetX/Y` 对本地角色无效；对其他观察者而言该角色是普通远端角色，服务端的目标值有效（`src/game/client/components/players.cpp:97-140`）。

## 4. 总体架构

```text
                 +---------------------------+
  客户端 A <----> |  权威牌局 CTableSession   |
  客户端 B <----> |  (规则/状态/计时/重连)     |
  客户端 C <----> +-------------+-------------+
                               |
                    +----------v-----------+
                    |  CCardPresenter      |
                    |  逐观察者投影/虚拟ID   |
                    +----------+-----------+
                               |
              +----------------+----------------+
              |                                 |
      CCardCharacter (服务端)             CCardAudio
      位置/朝向/表情/皮肤按观察者改写       音效/音乐调度
```

- **权威层**只认牌与座位，不认屏幕坐标。所有动作先经过规则校验，再产生事件。
- **呈现层**把权威状态投影到某个观察者的桌面：座位重排、手牌展开、牌背、出牌动画、按钮命中、眼朝向、表情。
- **输入层**把鼠标/按键边沿翻译成意图（选牌、确认、叫分、不要），不直接改牌局。
- **绝不把投影后的坐标写回权威状态**。投影是纯函数：`Project(viewer, canonicalState) -> viewState`。

## 5. 座位、桌面与视线

### 5.1 三桌镜像

地图为每局准备三张相同的圆桌，分别位于三个互不可见的房间。玩家 `v` 进入自己的桌 `v`：

- 自己恒在桌子下方座位（屏幕下缘中央）。
- 下家在右上，上家在左上（顺序可按顺时针固定，见 5.2）。
- 另外两人的真实角色留在各自桌上，对 `v` 不可见；`v` 看到的是呈现层生成的虚拟角色。
- 三张桌子的美术完全相同，因此不需要任何地图旋转或客户端缩放。

这样做的原因：客户端相机永远跟随本地角色且不能由服务端旋转。若三人共用一张桌，不可能让三个人同时“在下方”。三桌镜像把“以自我为中心”变成空间上的事实，而不是坐标变换的技巧。

### 5.2 座位顺序

权威座位 `seat[0..2]` 固定为出牌顺序（0→1→2→0）。对观察者 `v`：

```text
relative(s) = (s - v + 3) mod 3
relative = 0 -> 下方（自己）
relative = 1 -> 右上（下家）
relative = 2 -> 左上（上家）
```

叫分从 `seat[0]` 开始，出牌从地主开始；所有客户端看到的“下家”都是自己的真实下家，因此顺序直观一致。

### 5.3 视线映射

不要在客户端之间传“朝向角”。权威层记录**语义注视目标**：

```text
Gaze = { kind: SEAT | POINT | NONE, seat, pointCanonical }
```

- `SEAT`：看向某位玩家。`POINT`：看向桌面某点（含空点）。`NONE`：默认平视。
- 本地玩家 `v` 的注视目标由 `v` 自己的鼠标目标换算：若射线落在某座位角色附近，记为 `SEAT`；否则把世界点转成该桌的规范坐标，记为 `POINT`。
- 对观察者 `u` 绘制玩家 `s` 的眼睛时：

```text
from = P_u(s)                  // s 在 u 桌上的座位位置
to   = P_u(Gaze.seat)          // 若为 SEAT
     = P_u(Gaze.pointCanonical) // 若为 POINT
target = to - from             // 发给 u 的 DDNetCharacter.m_TargetX/Y
```

因为 `P_u` 已经是 `u` 桌上的位置，A 看向 B 时，在 B 的桌上就是“从 A 的座位指向 B 的座位”，与 B 自己的直观一致。这里只做一次投影；把已经投影过的向量再投影一次才是错误来源。

- 本地玩家自己的眼睛由客户端鼠标决定，服务端不覆盖；这正是“自己看哪里就是哪里”。
- 表情（`Sv_Emoticon`）同样按语义发送：对每个观察者，用该观察者桌上的发送者虚拟 ID 发送；`Translate` 或显式 ID 映射保证气泡出现在正确的人头上。

### 5.4 桌面坐标

规范桌面坐标以桌子中心为原点，下方座位（本地角色）`(0, +150)`，右上 `(+180, -100)`，左上 `(-180, -100)`；手牌扇形在 `y=+230` 到 `+280`、`x=±300`；出牌区与按钮在中心 `(0, 0)` 附近。

这些数值受一个硬上界约束：客户端把瞄准偏移裁剪到 `GetMaxMouseDistance()`，默认配置下（`cl_dyncam=0`、`cl_mouse_followfactor=0`）该值等于 `cl_mouse_max_distance` 的默认 400（`src/game/client/components/controls.cpp:519-526`、`src/engine/shared/config_variables.h:114`）。所有可点元素必须落在本地角色周围约 360 单位内（留 10% 余量）：

```text
手牌两端 (±300, +280) 距本地角色 (0, +150)：sqrt(300² + 130²) ≈ 327
对面座位 (±180, -100) 距本地角色 (0, +150)：sqrt(180² + 250²) ≈ 308
```

早期草案把座位放在 `(±300, -120)`、本地角色放在 `(0, +220)`，两点相距约 453 单位，已明显超限：玩家能看见却指不到。因此桌面必须比视觉上更紧凑。若玩家开启 `cl_dyncam`，上限改为 `min(200/FollowFactor + Deadzone, cl_dyncam_max_distance)`，通常更小；M1 必须在默认配置与开启动态相机两种情况下实测，不能只在调大 `cl_mouse_max_distance` 的配置下验收。

### 5.5 桌型与旁观

#### 5.5.1 参数化座位数

权威层 `CTableSession` 以 `SeatCount ∈ {2,3,4}` 参数化，不写死 3：

```text
relative(s) = (s - v + N) mod N     // N = SeatCount
relative = 0 -> 下方（自己）
relative = k -> 按顺时针排在第 k 个邻位
```

5.2 节的三人公式是上式在 N=3 时的特例（1=右上、2=左上）；N=4 时为下、右上、正上、左上。座位几何仍需满足 5.4 节的 360 单位瞄准上限，因此四人桌的对面两个座位比三人桌更靠内。

#### 5.5.2 各桌型的规则差异

- **三人桌（默认）**：标准斗地主，一副牌 54 张，17/17/17 + 3 张底牌。
- **两人桌**：地主对单农民变体。牌数、底牌数、牌型集合与三人桌不同，策略深度也不同（无“上家不要、下家压”的博弈），文档不宣称与三人桌等价。首版仅提供接口与基本实现，不在 M2 冻结其平衡性。
- **四人桌**：一副牌 + 三农民的变体。**具体发牌数（常见为 13/13/13/13 + 2 张底牌）与地主是否独战三人都需查证权威规则后再冻结，本阶段只预留参数化接口，不写死数值。** M2 前必须先把规则写成可测试的规格，否则不实现。

#### 5.5.3 旁观

- 旁观者 `SeatId = -1`，只收公共投影：桌面、出牌区、各家牌背数量、身份、公共音轨。
- 旁观者不接收任何手牌皮肤名。即使作弊客户端读取快照，也只能看到牌背（8.5 节）。
- 旁观者占用一个真实连接槽，但不占牌桌的虚拟 ID 预算。
- 旁观大厅是独立房间，用自由视角或固定俯瞰位，不参与任何桌的座位重排。

## 6. 交互设计

### 6.1 原则

- 不出现聊天框输入、控制台命令或需要打字的功能。
- 鼠标负责“指向与选择”，跳跃负责“确认”，与用户提出的“跳跃是发牌”一致。
- 所有动作在服务端二次校验；客户端选择状态只是意图，不具权威性。
- 误触保护：出牌必须“先选牌、再确认”；`不要` 是独立按钮，不能由清空选择触发。

### 6.2 键位表

| 输入 | 大厅 | 叫分 | 抢地主 | 明牌 | 出牌 | 结算 |
|---|---|---|---|---|---|---|
| 鼠标移动 | 指向按钮/牌 | 指向 1/2/3/不叫 | 指向抢/不抢 | 指向明/不明 | 指向手牌/按钮 | 指向“下一局” |
| 左键（Fire 按下沿） | 按下“发牌” | 选中叫分按钮 | 选中抢/不抢 | 选中明/不明 | 切换选中/取消该牌；按下按钮 | 按下“下一局” |
| 跳跃（Jump 按下沿） | 发牌 | 确认当前叫分 | 确认 | 确认 | 有选牌则出牌；无选牌则提示 | 下一局 |
| 钩子（Hook 按下沿） | — | 取消焦点 | 取消焦点 | 取消焦点 | 清空已选牌（不判负） | — |
| 滚轮上/下 | — | — | — | — | 在手牌中前后移动焦点 | — |
| 数字键 1/2/3 | — | 叫 1/2/3 分 | — | — | — | — |
| 数字键 4 | — | 不叫 | — | — | — | — |
| 原生表情轮 | 可用 | 可用 | 可用 | 可用 | 可用 | 可用 |
| Tab 记分板 | 显示累计分/身份 | 同左 | 同左 | 同左 | 同左 | 同左 |

说明：

- `Fire` 在牌桌上不发射武器：牌桌角色不持有武器，输入在 `OnDirectInput` 被截获。
- `Jump` 不是“跳”，而是确认；角色被冻结，不会产生位移。
- 叫分也可以完全用鼠标完成：指向按钮 + 跳跃，或左键直接按下。
- `提示` 按钮在出牌阶段可用：服务端在合法候选中循环，不自动出牌；选中后仍需确认。
- 数字键 1/2/3/4 与滚轮在原生客户端中属于武器切换输入。牌桌模式下它们被 `OnDirectInput` 截获并重定义为叫分与焦点移动，不再切枪；因此截获必须完整覆盖 `m_WantedWeapon`、`m_NextWeapon`、`m_PrevWeapon`，不能只拦 `m_Fire` 与 `m_Jump`。截获有遗漏时，症状是角色切枪或开火，而不是牌局动作出错——这与“牌桌角色不持有武器”叠加后可能表现为武器图标变化，容易被误判为客户端 bug。
- 表情：只能用**外层表情轮**。它直接发送 `CNetMsg_Cl_Emoticon`（`src/game/client/components/emoticon.cpp:207` 起），不经过聊天命令，符合约束。**内层眼睛表情轮不可用**：它构造 `/emote normal|pain|happy|surprise ...` 聊天命令（`emoticon.cpp:223` 起），会打开聊天框。牌桌模式应屏蔽该路径并在 MOTD 说明，眼睛表情改由服务端按座位语义驱动。
- 表情受限流：`sv_emoticon_ms_delay` 与 `sv_global_emoticon_ms_delay` 默认各 3000 ms（`src/engine/shared/config_variables.h:562-563`）。连续发表情会被丢弃；若牌局需要更频繁的情绪反馈，应在服务端配置里显式调低并写入配置样例，不能假设可以连发。

### 6.3 命中测试

- 服务端不能把 `TargetX/Y` 当成简单的 `charPos + target`。正确做法是走 `CPlayer::CCameraInfo::ConvertTargetToWorld(Position, Target)`（`src/game/server/player.cpp:1111-1123`）：客户端的真实缩放、死区、跟随系数由扩展消息 `Cl_CameraInfo` 上报（字段 `m_Zoom/m_Deadzone/m_FollowFactor`，`datasrc/network.py:568-572`；服务端接收于 `src/game/server/gamecontext.cpp:2822`），换算时含 `(length(Target) - deadzone) * followFactor/100` 的偏移项与缩放乘数。
- 该消息在当前客户端每次连接必发一次：初值 `m_LastZoom = 0.0f`（`src/game/client/gameclient.cpp:708`），而实际缩放为 1.0，故 `Zoom != m_LastZoom` 成立（发送条件见 `gameclient.cpp:2377-2390`）。观战状态不发，沿用上次值（`gameclient.cpp:2328-2334`），与牌桌无关。未收到时 `Reset()` 给出 zoom 1、deadzone 0、followfactor 0（`player.cpp:1159-1165`），换算退化为线性；此时不应静默按默认值命中，而应只启用角度分区与离散选牌。
- 但“坐标准不准”与“指不指得到”是两件事。瞄准半径的裁剪发生在客户端 `ClampMousePos`（`src/game/client/components/controls.cpp:487-512`），`ConvertTargetToWorld` 只能正确解释客户端已经裁剪过的结果，无法解除上限。因此 5.4 节的 360 单位布局约束仍成立，必须同时满足。
- 指针是客户端自己绘制的武器图标光标，而非系统箭头：`CHud::RenderCursor` 在 `m_aTargetPos` 处按本地角色当前武器选择贴图（`src/game/client/components/hud.cpp:609-654`）。因此指针可见，但其外观由“当前武器”决定——牌桌模式剥除武器后它固定渲染为 0 号武器图标（锤子）。服务端无法改变这个图标，不应把它当作牌面或按钮的一部分来设计。
- 由于指针外观与牌面无关，且其位置依赖 `m_aTargetPos`（`src/game/client/components/controls.cpp:430`，含相机缩放与动态相机偏移项），命中反馈不能只靠指针本身：悬停抬升、高亮描边、选中下划线与广播提示共同承担“指到了哪张牌”的告知。
- 手牌命中盒按“牌槽”而不是按 64×64 精灵：重叠时以露出区域为准，从左到右、从上到下取最近者。
- 兜底：当目标落在瞄准半径边缘、或收到的相机参数异常时，退化为以座位为圆心的**角度分区**命中——桌面切成宽扇区并加滞回，扇区边界不落在牌缝上。20 张手牌时角分区会很窄，故它只作兜底，主路径仍是精确坐标 + 牌槽命中盒；键盘与滚轮的离散选牌必须始终可用。
- 悬停只改呈现层的高亮与抬升，不改变牌局；按下沿才切换选中。
- 每个动作带 `epoch` 与 `actionSeq`；旧回合、非当前座位、重复包一律丢弃并记录。

### 6.4 防误触与可访问性

- 出牌需两次独立输入（选牌 + 确认）；`不要` 需指向按钮并确认。
- 选中状态在牌被抬升 24 单位、并在牌下加一条细激光下划线（颜色取现有激光类型，不新增协议）。
- 服务端用广播（`SendBroadcast`）显示“轮到你 / 已选 3 张 / 非法牌型 / 必须大过”等状态；广播是原生 UI，不涉及输入。
- 手牌顺序支持“按点数”“按花色”两种稳定排序；选中状态按牌 ID 记忆，排序后不丢失。
- 无障碍备选路径（不替代主路径，而是在无鼠标精瞄或指针精度不足时启用）：**武器槽作模式键**——锤=选牌、枪=出牌、霰弹=不要、雷=提示、激光=表情；选牌模式下用左右方向键或滚轮逐张移动焦点，左键切换选中，跳跃确认。该路径与数字键叫分不冲突，因为按阶段分派：叫分阶段数字键仍叫分，仅出牌阶段才把武器槽解释为模式；同一阶段不得让同一个键有两种含义。
- 出牌与不要必须在不同模式下，不可逆动作需二次确认并显示确切牌组与牌型；任何选牌、模式、阶段变化都使上一次确认失效。

## 7. 规则引擎

### 7.1 牌与牌型

- 54 张：`3<4<...<10<J<Q<K<A<2<小王<大王`；四种花色只影响显示，不影响大小。
- 牌型：单张、对子、三张、三带一、三带二、顺子（≥5，不含 2/王）、连对（≥3 对，不含 2/王）、飞机（连续三张，可带同数量的单或对）、四带二（两张单或两对）、炸弹、王炸。
- 比较：同类型同长度比主牌；炸弹压普通牌；王炸压炸弹；不同类型或不同长度不可比。
- 带牌分解存在歧义（同一手牌可拆成不同的三顺核心与翼牌）。识别时必须先枚举所有可能的连续三张核心，再对每种核心验证剩余牌是否恰好构成合法翼牌；多种分解同时合法时，取核心最大者，并写入测试固定该选择。
- 规则集需具名并版本化（如 `ddz-cn-classic-1`），因为带牌是否允许拆炸弹、翼牌能否重复、王能否作翼在各家规则中不一致。首版按上表实现，不宣称“通用标准”。
- 规则引擎与服务器/实体解耦，纯 C++，可在 `testrunner` 中穷举测试。

### 7.1.1 发牌随机性与可复现

- 牌局不复用世界 RNG。`CGameContext` 的世界 RNG 会被地图、武器等逻辑消耗，直接共用会使同一主种子在不同服务器状态下发出不同牌。每局单独持有一个 `CPrng`（PCG-XSH-RR，`src/game/prng.cpp:11`），主种子由 `secure_random_fill` 取得（`src/game/server/gamecontext.cpp:4172` 已是服务端取种方式），局内序号由主种子派生。
- 洗牌用 Fisher-Yates，从 53 递减到 1；每步的取值必须用拒绝采样消除取模偏差，不能直接 `% (i+1)`。
- 主种子与规则版本号写入日志，作为复盘与申诉依据；`testrunner` 用固定两字种子做黄金用例，保证同一版本、同一种子、同一座位映射下发出的牌与合法着法序列完全一致。
- 主种子只决定发牌，不承担公平性审计之外的任何作用；牌局过程中不得再消费该 `CPrng`，否则重放无法对齐。

### 7.2 状态机

```text
Lobby -> Dealing -> Bidding -> Robbing -> Reveal(可选) -> Playing -> Settling -> Lobby
```

- `Lobby`：三人到齐后，任意一人跳跃/发牌开始。
- `Dealing`：洗牌、发 17/17/17、留 3 张底牌；发牌动画期间不接受出牌输入。
- `Bidding`：从 `seat[0]` 起每人一次叫分（0-3），只有严格高于当前最高分才有效；最高者成为候选地主。全不叫则用新派生种子重发。
- `Robbing`：抢地主。由 `sv_ddz_rob` 控制（默认开启）。从候选地主的下家起依次询问“抢/不抢”，每被抢一次候选地主易主，原候选者在其轮次可再抢回；一轮无人再抢即定。每抢一次计入 ×2 倍数，设可配置上限 `sv_ddz_rob_max`（默认 3），避免无限拉锯。
- `Reveal`：明牌。由 `sv_ddz_reveal` 控制（默认开启）。仅地主在首次出牌前可选择明牌或不明；明牌使地主手牌对所有观察者可见，倍数按 `sv_ddz_reveal_mult` 计（默认 ×2）。实现上只是呈现层把地主手牌从牌背皮肤换成真实牌面，不新增任何协议。
- `Playing`：地主先出；一轮内必须同型压过或不要；两家连续不要后，最后出牌者获得新一轮自由出牌权。
- `Settling`：算分、亮牌、逐项展示倍数，等待下一局。

### 7.3 计分与超时

- 总倍数逐项相乘，任何一项都不应被隐藏：

```text
总分 = 底分 × 2^(炸弹次数 + 王炸次数) × 2^(抢地主次数) × 明牌倍数 × 春天倍数
```

- 底分 = 叫分（叫 0 视为 1）；春天（地主只出过一手且农民未出牌）与反春各 ×2。
- 地主赢：地主 `+2×总分`，两农民各 `-总分`；农民赢反之。
- 结算广播必须逐项列出每一乘数及其来源（谁炸的、抢了几次、是否明牌、是否春天），并写入日志。分数对不上时玩家应能自助核对，而不是只能接受一个总数。
- 默认回合时限 30 s。超时：能不要则不要；必须出牌时从最小合法牌型中选一个，仍不自动提交，超时第二次才代打。叫分与抢地主的超时均视为放弃。
- 断线保留座位 60 s，期间自动按上述策略托管；归来后用同一连接重建手牌与选中状态。

### 7.4 不信任客户端

- 客户端只发送意图（选哪几张、要/不要、叫几分），服务端验证牌是否在手、牌型是否合法、是否大过上家、是否轮到自己。
- 任何非法动作只回给本人错误提示，不广播、不改变状态。
- 手牌、底牌、他人牌面绝不下发给非本人；虚拟牌 ID 的皮肤名对他人一律是“牌背”。

## 8. 呈现层

### 8.1 虚拟玩家与 ID 预算

原版客户端绘制一个角色需要 `ClientInfo`、`PlayerInfo`、`CNetObj_Character`、`CNetObj_DDNetCharacter` 的连续快照（`src/game/client/components/players.cpp:944` 起）。因此呈现层直接发这些 net object，不创建 `CPlayer` 实体：

- 每张牌一个虚拟 ID，逐观察者分配；同一 ID 在不同观察者快照中可代表不同牌，互不影响。
- 总预算按桌型分档：三人桌为 3 名真人（其中本地 1 名为真实 ID）+ 54 张牌 + 最多 3 张底牌 = 60 ≤ 63；四人桌为 4 + 54 + 3 = 61。地主标记与叫分指示若也用虚拟 ID 需额外 +1~2，此时三人桌 62、四人桌 63，仍在限内但已无余量，因此不应再为动画分配专用 ID——动画复用牌本身的 ID。
- 虚拟 ID 从“该观察者快照中未被真人占用的 ID”里分配，按会话稳定；加入/离开时重排一次，避免每帧抖动。
- `ClientInfo`：空名字或单空格，避免名字牌文字；`PlayerInfo`：`m_Local=0`、team 0；`m_PlayerFlags` 不含聊天/记分板标志。
- 不使用 `CPlayer`，避免污染玩家列表、投票、计分、Demo 与 `Translate` 映射。
- vanilla 16 槽客户端无法容纳 60 个 ID，连接时检测并拒绝进入牌桌，或只显示文字降级。

### 8.2 牌面与牌背

- 55 个牌面相关皮肤，加 2 个非牌面标记，全部 ≤24 字符，符合 `MAX_SKIN_LENGTH`（`src/engine/shared/protocol.h:111`）。
- 命名直接编码牌面语义，服务端日志与皮肤名一致，无需额外映射表：

```text
普通牌   ddz1_<rank><suit>   rank ∈ {3,4,5,6,7,8,9,10,j,q,k,a,2}
                            suit ∈ {s,h,c,d}  = 黑桃/红桃/梅花/方块
         例：ddz1_3s  黑桃3      ddz1_10h 红桃10
             ddz1_as  黑桃A      ddz1_2d  方块2
王       ddz1_jb  小王          ddz1_jr  大王
牌背     ddz1_back
标记     ddz1_lord 地主标记      ddz1_dealer 叫分/庄家指示
```

- `cards.h` 中的 `CardId -> SkinName` 必须是编译期可生成的纯函数（由 rank 与 suit 拼字符串），不写 54 行手工对照表；手工表是这类项目最常见的错源，且与规则引擎的牌枚举容易失去同步。
- 牌面绘制在身体 64×64 区域内：左上角放点数与花色，中央放一个大花色；其余区域透明；描边、脚、手、眼睛全部透明，避免 Tee 轮廓与表情干扰。
- 手牌重叠间距最小 32-36 单位，保证左上角信息始终可见。
- 牌背为统一图案，用于他人手牌、牌堆与发牌动画；地主标记与叫分指示各占一个虚拟 ID，且只发给需要看见它们的观察者。
- 选中牌抬升 24 单位；悬停抬升 8 单位；两者叠加时取较大值。

### 8.3 桌面与按钮

- 桌面：椭圆毡面、木边、中央出牌区、三个座位标记、手牌槽、按钮槽，全部是地图内嵌静态图像或普通 tile/quad 图层。
- 按钮：发牌、叫 1/2/3/不叫、出牌、不要、提示、下一局；位置固定，服务端维护命中盒；按下时用细激光矩形描边 + 音效反馈。
- 地主标记：地主座位上方放一个专用“地主”小 Tee 皮肤（或静态图标 + 激光圈）。首版用专用皮肤，避免静态图无法随座位变化。

### 8.4 动画

- 发牌：每张牌从桌面中心飞到目标手牌槽，0.3 s，二次缓出；只对本人显示牌面，对他人的牌在飞行中就是牌背。
- 出牌：选中的牌从手牌槽飞到中央出牌区，0.25 s；飞行中保持同一虚拟 ID，客户端按快照插值，不需要额外动画协议。
- 收牌：一轮结束，中央牌淡出/飞回赢家手牌方向，然后清空；用位置插值即可。
- 炸弹/王炸：中心播放原生爆炸特效（`CreateExplosion`，无伤害）并触发一次全桌音效。
- 所有动画时间以服务端 tick 计算，客户端只负责插值；不发送“开始/结束”之外的帧数据。

### 8.5 可见性与防泄漏

- 对观察者 `u`，他人手牌只发牌背皮肤；即使作弊客户端读取 `ClientInfo`，也只能看到牌背。
- 底牌只对地主可见；叫分阶段所有人都是牌背。
- 观众（未入座）只看公共信息：桌面、出牌区、牌背数量、身份；不继承任何人的手牌。
- Demo 录制只录公共快照；私有手牌不进入全服广播。
- 若采用私聊文字作为降级手段，须注意 `SendChatTarget` 在 `sv_demo_chat` 开启时会把定向消息也写进服务端 Demo（`src/game/server/gamecontext.cpp:669-677`）。该配置默认关闭（`src/engine/shared/config_variables.h:505`），本模式应显式要求其为 0，或另设不经 Demo 的私有输出路径。

## 9. 地图与音频

### 9.1 地图布局

`data/maps/doudizhu.map`：

- 每张桌型的房间数等于该桌的 `SeatCount`（N=2/3/4），每个房间的桌面美术相同，另加一个旁观大厅。
- 可见范围由客户端按自身宽高比与缩放计算：`IGraphics::CalcScreenParams`（`src/engine/graphics.cpp:4-29`）在默认缩放 1.0（`cl_default_zoom=10` 对应零档，`src/engine/shared/config_variables.h:171`）下给出约 1430×804（16:9）或 1238×929（4:3）的世界可见区，并受 1500×1050 上限约束。因此房间取 900×700 两种比例下都能完整容纳；玩家主动放大时必然看不全，这属于客户端侧行为，服务端不能锁定缩放，也不应据此裁剪牌桌。不做传送、不做速度/冻结/激光/开关 tile，避免物理干扰。
- 只保留最小 `LAYERTYPE_GAME` 碰撞层（桌子外圈与房间边界），其余为普通 tile/quad 装饰层。
- 出生点固定在各自桌的下方座位；进入牌桌后角色被冻结（`CHARACTERFLAG_MOVEMENTS_DISABLED`，服务端写于 `src/game/server/entities/character.cpp:1354`，客户端在 `src/game/client/gameclient.cpp:1921` 读取后关闭预测），但仍保留瞄准输入。
- 保留本地真实角色是刻意的：客户端相机与预测都以本地角色为锚点，没有它就没有可用的视角。因此 `CanSpawn` 必须覆盖为“仅三名入座者可在本桌出生”，观众与第四人不生成角色（`src/game/server/gamecontroller.h:203`）。若冻结与预测仍冲突，回退方案是让玩家以观众身份入座、由呈现层另发本地角色，见第 12 节。

### 9.2 资源

- 内嵌 RGBA 图像：桌面、木边、按钮、牌桌标记、规则帮助图。所有玩家下载地图即可看到，无需额外资源。这些图像对所有客户端相同，因此能承担公共美术，但承担不了私密手牌（原因见 3.2.1 节）。
- 牌面皮肤不在地图中：它是客户端皮肤缓存，需要一次性安装或配置下载源。地图内可以放一张“牌面图鉴”静态图帮助辨认，但不能代替动态手牌。
- 资源由 `tools/doudizhu/generate_assets.py` 离线生成（Pillow），源文件与许可证一并入库；字体使用可再分发的开源字体（如 OFL 的 Noto/DejaVu），不直接嵌入系统字体。

### 9.3 地图元数据

新增一个 UUID 地图项类型（只改共享头 `src/game/mapitems_ex_types.h` 与 `src/game/mapitems_ex.h`，客户端会忽略未知类型，不改变渲染）：

```text
UUID(MAPITEMTYPE_DOUDIZHU, "mapitemtype-doudizhu@ddnet.tw")
```

结构包含：

```text
table[]: { anchorX, anchorY, rotation, seatSpawn[N], buttonRects[] }  // N = SeatCount
music:   { tempoBpm, loop, noteCount, note[] }
note[]:  { startTick, soundIndex, velocity, channel }
```

若希望连共享头也不改，可退化为“未被引用的内嵌图像的 `m_ImageData` 作为二进制块”；该方式更隐蔽但依赖生成器，不如 UUID 类型清晰。首版选 UUID 类型。

### 9.4 音乐

首版采用**实时采样序列器**（用户已选定），不用离线 Opus 循环作主方案。

- 地图内嵌 24-40 个 Opus 采样：一个音色、约两个八度、强弱两档，加少量打击音；受 64 个地图音效上限约束。
- 服务端读取 `music.note[]`，每 tick 检查 `startTick`，用新增的两个 helper 触发：`CreateMapSound(pos, soundIndex, mask)`（世界定位）与 `SendMapSoundGlobal(clientId, soundIndex)`（逐人定向）。
- 客户端以 20 ms tick 粒度播放，网络抖动会造成几毫秒到几十毫秒的偏差；没有连奏、弯音、踏板、渐强。音量只能靠选择不同采样档位近似，不能逐音符渐变。

**逐人分发设计**：

- `CCardAudio::EmitNote(viewerClientId, soundIndex)` 走 `SendMapSoundGlobal(viewerClientId, soundIndex)`，带 `MSGFLAG_NORECORD`，实现方式直接照搬 `CGameContext::CreateSoundGlobal`（`src/game/server/gamecontext.cpp:492-509`）。
- 每个观察者维护独立的“音轨选择”：例如本人回合计时紧张段、他人回合平缓段、观战只听公共轨、地主起身时切胜利动机。每个 tick 只向该观察者发它那条轨应当响起的采样索引，因此三人可以同时听到不同的曲子，且互不知晓对方听到什么。
- 逐人三轨**不会把 64 个地图音效上限乘三**：采样索引空间是地图级共享的，变的只是分发目标；仍受同一批 64 个采样的总时长与体积约束。
- 情感反馈类短音效（出牌、炸弹、倒计时）同样走定向通道，可以做到“只有当事人听到提示音”，不干扰其他两人。

**回退档**：保留 `sv_ddz_music_mode=opus`，切换为离线渲染的 Opus 循环作地图音源。代价是服务端只能选“哪张地图/哪个阶段”，不能逐人切换、不能在回合中无缝变奏；但胜在稳定、不受网络抖动影响。

**明确不承诺**：原版客户端不能接收 MIDI 事件并合成；不能按客户端调音高或音量；不能让服务端启停地图音源。采样序列器是 20 ms 量化的近似，不是 MIDI 合成。

## 10. 代码改动清单

只改服务端与共享数据定义；不新增客户端渲染分支。

| 文件 | 内容 |
|---|---|
| `src/game/server/doudizhu/cards.h/.cpp` | 牌 ID、点数/花色、排序、`CardId -> SkinName` 生成函数 |
| `src/game/server/doudizhu/rules.h/.cpp` | 牌型识别、比较、合法候选、提示 |
| `src/game/server/doudizhu/session.h/.cpp` | 状态机（含抢地主与明牌）、发牌、计分、超时、重连；`SeatCount` 参数化 |
| `src/game/server/doudizhu/seats.h/.cpp` | 桌型（2/3/4 人）、座位分配、旁观席、相对座位投影 |
| `src/game/server/doudizhu/presenter.h/.cpp` | 逐观察者投影、虚拟 ID 分配、快照发送 |
| `src/game/server/doudizhu/input.h/.cpp` | 鼠标命中、按键边沿、意图转换、防抖 |
| `src/game/server/doudizhu/mapdata.h/.cpp` | 地图元数据解析、桌位/按钮/音符 |
| `src/game/server/doudizhu/audio.h/.cpp` | 音效与音乐调度、地图音效 helper |
| `src/game/server/gamemodes/doudizhu.h/.cpp` | `IGameController` 子类，注册 `sv_gametype=doudizhu` |
| `src/game/server/gamecontext.cpp` | 注册控制器；新增 `CreateMapSound`/`SendMapSoundGlobal` |
| `src/game/server/entities/character.cpp/.h` | 牌桌模式下截获输入、按观察者改写呈现位置/朝向/皮肤、抑制普通 snap |
| `src/game/server/player.cpp` | 冻结/解冻、座位与重连挂钩（尽量少改） |
| `src/game/mapitems_ex_types.h`、`mapitems_ex.h` | 新增地图项 UUID 与结构（客户端忽略） |
| `src/test/doudizhu_*_test.cpp` | 规则、投影、输入、ID 预算、地图解析测试 |
| `CMakeLists.txt` | 新源文件加入 `GAME_SERVER` 与 `TESTS` |
| `data/maps/doudizhu.map`、`data/mapres/doudizhu/*` | 地图与静态资源（生成） |
| `tools/doudizhu/generate_assets.py` | 离线生成图像与地图元数据 |

关键改动点：

1. 控制器注册：`src/game/server/gamecontext.cpp:4267-4270` 目前只有 `mod` 与 DDNet 两个分支，需在此之前插入 `doudizhu` 分支。注意 `OnConsoleInit` 早于控制器构造，且地图切换会销毁并重建控制器；所有控制台命令回调必须通过 `CGameContext` 的稳定 `this` 动态取当前控制器，不能缓存控制器指针。`doudizhu` 不在保留 gametype 列表（`DM/TDM/CTF/LMS/LTS`）中，不会触发该断言。
2. `CCharacter::Snap` 在牌桌模式下：
   - 本地玩家：发真实 ID，位置为其所在桌的下方座位，正常相机与预测。
   - 其他玩家：不发真实角色，改由呈现层发虚拟角色。
3. `CCharacter::OnDirectInput` 在牌桌模式下把输入交给 `CCardInput` 后返回，不执行武器/跳跃逻辑。
4. 呈现层在每个观察者的 `Snap` 中先发 54 张牌与 2 个虚拟对手，再让 `m_World.Snap` 跳过牌桌角色；需要一个小型顺序钩子或控制器标志，避免重复角色。
5. `CPlayer::Snap` 对虚拟 ID 不适用（虚拟 ID 不是 `CPlayer`），由呈现层直接发 `ClientInfo`/`PlayerInfo`。
6. 计分板：`SnapPlayerScore` 返回累计分，Tab 可看；不把分数写进聊天（`src/game/server/gamecontroller.h:157`）。

## 11. 里程碑与验收

### M0 基线（0.5 天）

- 新工作树可配置、可编译 `game-server` 与 `testrunner`。构建产物名由 `SERVER_EXECUTABLE` 决定（`CMakeLists.txt:209` 默认 `DDNet-Server`），目标名固定为 `game-server`（`CMakeLists.txt:3266`）与 `testrunner`；测试经 `run_cxx_tests_verbose`（`CMakeLists.txt:3557`）运行，不要在脚本里写死产物名。
- 原 `edge-aim` 工作树无改动。

### M1 呈现原型（3-5 天，决定项目可行性）

目标：在一张桌子上，用 6 张牌验证“虚拟 ID + Tee 皮肤 + 逐观察者位置 + 眼朝向 + 表情”。

**实施状态（2026-12-10 实测）**：代码已落地并通过 46 项单元测试，三端联机入座 0/1/2 已确认，**六项判据已在服务端投影层面全部通过**（`tools/doudizhu/check_projection.py` 退出码 0）。判定依据是服务端发出的快照值，不是客户端像素：执行环境每条命令运行在独立合成桌面，客户端窗口拿不到 `SDL_WINDOW_INPUT_FOCUS`，截图在 `WindowActive()` 处静默返回。像素级复核须在交互式桌面执行 `bohrium/doudizhu_m1/run-m1.ps1`。验收步骤与判据见 `M1_ACCEPTANCE.zh-CN.md`。

验收：

- 三个客户端各自看到自己在下方、另外两人在上左/上右；A 看向 B 时，在 B 的屏幕上 A 的眼睛看向自己。
- 牌面皮肤能被原版客户端加载；未安装皮肤时显示牌背并给出提示，不显示 `dummy` 占位。
- 地主标记 `ddz1_lord` 与牌背 `ddz1_back` 能在同一屏同时出现且不串位，地主标记只发给应看见它的观察者。
- 空名字虚拟角色不出现难看的名字牌；若无法隐藏，改用别名 + 透明背景美术，仍可接受。
- 64 槽客户端在 3 人 + 54 牌 + 3 底牌 + 2 标记下不丢角色。
- 记录一次 3 客户端截图；若牌面不可读或皮肤无法分发，**在此停止并回到方案层决策**，不进入 M2。

### M2 规则引擎（3-4 天）

- 完整牌型、比较、候选生成、计分、春天、炸弹倍数。
- 抢地主与明牌的完整流程：候选地主易主、抢回、抢的次数上限、明牌只限首次出牌前、明牌后倍数生效。
- 单元测试覆盖：顺子长度与 2/王限制、飞机带单/对、四带二、炸弹互压、王炸、必须大过、两家不要后重置、超时代打、重连恢复、全不叫重发、抢地主后地主归属、明牌对皮肤名的影响。
- 随机种子可复现；测试固定种子与真实取种分离：生产用 `secure_random_fill`（`src/base/secure.cpp:83`）只取主种子，局内发牌走独立的 `CPrng` 并禁止拒绝采样以外的取模。

### M3 完整牌桌（5-7 天）

- 54 张牌、叫分、抢地主、明牌、底牌、地主标记、出牌/不要/提示、结算、下一局。
- 三个真实客户端完成一整局；无聊天输入、无控制台命令。
- 服务端审计：非本人手牌皮肤名均为牌背（明牌阶段仅地主除外）；日志不打印他人手牌。

### M4 地图、音频、动画（4-6 天）

- 专属地图按桌型的房间数、按钮、牌桌美术、规则帮助图。
- 发牌/出牌/收牌动画；炸弹特效；原生音效。
- 采样音乐：至少一首可循环的短曲，节拍与牌局阶段匹配；记录实际延迟与掉音。
- **逐人音轨联机验证**：三个客户端同时在线，各自听到与自身状态匹配的音轨，互不干扰；记录不同音轨之间的实际偏差与时序抖动。

### M5 健壮性（3-5 天）

- 断线 60 s 重连、托管、超时、观众、Demo。
- 3 人 × 30 局压力测试；快照大小与 CPU 占用记录。
- 2 人/4 人桌各一轮基本可用性验证，旁观席在满员时不被误分配座位。
- 0.7/sixup 与 16 槽客户端的明确拒绝路径。
- 安装说明、皮肤包、地图下载、服务端配置样例。

## 12. 风险与回退

| 风险 | 影响 | 回退 |
|---|---|---|
| 皮肤无法自动分发 | 玩家看到牌背 | 一次性皮肤包 + MOTD 指引；或自建 `cl_skin_download_url`；最差降级为私聊文字手牌（仅显示，不作为输入） |
| 64 槽不足 | 少牌/丢角色 | 只支持现代客户端；或把他人手牌合并为“牌堆”图元，减少 ID |
| 名字牌无法隐藏 | 桌面杂乱 | 虚拟角色用空名/空格；仍不行则用无 `PlayerInfo` 的纯图元替代（需重新验证渲染路径） |
| 方形牌面不可读 | 手牌难辨认 | 放大左上角信息、减少重叠、改用两行手牌；仍不行则牌面改为“点数+花色”极简图标 |
| 输入截获与预测冲突 | 本地角色抖动/漂移 | 冻结 + 清除输入 + 服务端校正；必要时让玩家以观众身份入座，另发本地角色 |
| 瞄准上限限制桌面尺寸 | 远端牌/座位指不到 | 桌面压到本地角色周围 360 单位内；手牌分两行或缩小间距；启用武器槽模式键 + 离散焦点移动（6.4 节），完全不依赖指针精度 |
| 采样音乐节奏不稳 | 听感差 | 改为离线 Opus 循环；放弃逐音符实时合成 |
| 地图元数据新类型 | 老客户端不识别 | 客户端本就忽略未知类型；用 `map_extract` 验证地图仍可加载 |

## 13. 已确认的决策（2026-12-10）

四项已由用户逐条确认，不再开放讨论；如需变更按新需求重新评估。

1. **牌面分发**：接受“首次进入需装皮肤包，或客户端把皮肤下载源指向自建地址”作为前提。落点：3.2 节（社区无现成套件、需自制）、8.2 节（命名规则）、9.2 节（地图只承担公共美术）。后台调查已确认无法走地图内嵌皮肤路线（见 3.2.1）。
2. **叫分规则**：抢地主、加倍、明牌都加上。落点：5.5.2 节（桌型）、7.2 节（新增 `Robbing` 与 `Reveal` 阶段）、7.3 节（倍数乘积与逐项广播）。配置项 `sv_ddz_rob`、`sv_ddz_reveal`、`sv_ddz_rob_max`、`sv_ddz_reveal_mult` 均默认开启且可由服主关闭。
3. **音乐**：接受 20 ms 量化的实时采样序列器，并要求可逐人不同。落点：3.4 节（定向通道已核实）、9.4 节（`SendMapSoundGlobal` 逐人分发、独立音轨）。保留 `sv_ddz_music_mode=opus` 作回退档。
4. **人数**：需要预留 2/3/4 人桌与旁观席位。落点：新增 5.5 节（`SeatCount` 参数化、旁观的 `SeatId=-1`）、9.1 节（房间数与旁观大厅）。四人桌的具体发牌数与规则细节**待查证，M2 前单独冻结**。

四项已定，可进入 M0/M1。M1 的三客户端截图评审仍是硬门槛：牌面不可读或皮肤无法分发时，回到方案层重新决策，不直接铺开完整 54 张牌。

以上四项确定后，M1 可以立即开始；M1 的截图评审通过之前，不投入完整 54 张牌与规则联调。

## 14. 实测与设计不符之处（2026-12-10 起，2026-12-11 补至 26 条）

以下各条均为本机真实构建与运行所确认，修正对应的设计假设，避免后续重复踩坑。

1. **`bindaddr 127.0.0.1` 需配合 `sv_ipv4only 1`**。`BindAddr.type` 由 `sv_ipv4only` 决定（`src/engine/server/server.cpp:3427`），而 `sv_ipv4only` 默认 0（`config_variables.h:463`）。默认配置下服务端还会开一个 IPv6 套接字，指定 `127.0.0.1` 时该套接字绑定失败（`10049`），进程随后退出。
2. **`gfx_width` / `gfx_height` 不存在**。客户端日志给出 `No such command: gfx_width.`。`config_variables.h:417-418` 只有 `gfx_screen_width`、`gfx_screen_height`，且注释说明仅纯全屏模式生效，与 `gfx_fullscreen 0` 冲突。窗口尺寸改用客户端默认值。
3. **econ 不回显命令输出**。连接与认证正常，发 `sv_gametype` 后只收到 `Client authed`，没有变量值。因此联机验收用 `logfile` 落盘的 `server.log` 判定，而不是 econ 的 stdout。`logfile` 必须以绝对路径给出：`main.cpp:198` 用 `TYPE_SAVE_OR_ABSOLUTE`，带目录的相对路径解析到用户目录下会失败。
4. **`sv_gametype doudizhu` 必须整组作为一个 argv 传入**。`console.cpp:948` 对每个 argv 单独执行一行，拆成两个参数会变成“查询 `sv_gametype`（输出默认值 `ddnet`）”加“执行命令 `doudizhu`（`No such command`）”。用 `-f 配置文件` 最稳。
5. **服务端进程必须由长任务持有**。`Start-Process` 启动的进程随命令会话结束被回收。
6. **固定视觉 ID 预算已定为 64 满配**。`CVisualId`：`FIRST = 5`、自己手牌 20、对手牌背 `3 × 5 = 15`、公共出牌 20、按钮 4，合计 `5 + 59 = 64`。`static_assert(LIMIT <= LEGACY_MAX_CLIENTS)` 已加。四人桌必须缩段（优先缩公共出牌段）。
7. **`SetSolo(true)` 与 `SetLiveFrozen(true)` 必须移除**。前者让客户端按 `cl_show_others_alpha`（默认 40）画其他 Tee，牌面与牌背会变半透明；后者在客户端渲成冰冻外观（`gameclient.cpp:1921` → `players.cpp:970-982`）。二者都会直接使 M1 的 4.5 项不通过。
8. **构建产物需要手动复制 MinGW 运行库**。缺 `libstdc++-6.dll` 等三件套时进程以 `0xC0000139` 退出；重新链接后要重新复制。
9. **执行代理的进程运行在私有桌面，GUI 验收需在用户桌面执行**。实测：命令进程的 `GetThreadDesktop` 为 `exebox-*`，会话输入桌面为 `Default`；由它派生的记事本窗口只出现在私有桌面，`EnumDesktopWindows(Default)` 中不存在。屏保未运行（`SPI_GETSCREENSAVERRUNNING = 0`）、无 `LogonUI`，因此与息屏无关。后果：`SendInput`、`SetCursorPos`、`SetForegroundWindow` 均失败，`BitBlt` 只取到窗口边框（`capture-attempt-bitblt.png` 中 96.72% 像素为纯黑）。验收因此改为在用户自己的桌面执行 `bohrium/doudizhu_m1/run-m1.ps1`，该脚本先比对这两个桌面名，不一致则退出码 3 终止。详见 `M1_ACCEPTANCE.zh-CN.md` 第 0 节。
10. **`Net.Ipv4AndIpv6Work` 全量测试失败属环境限制**（UDP 双栈在本机不可用），与斗地主代码无关，不计入回归。
11. **客户端截图路径被 `WindowActive()` 完全阻断**。`CGraphics_Threaded::ScreenshotDirect` 先清 `m_DoScreenshot`，再 `if(!WindowActive()) return;`（`src/engine/client/graphics_threaded.cpp:706`），而 `WindowActive()` 读 `SDL_GetWindowFlags & SDL_WINDOW_INPUT_FOCUS`（`backend_sdl.cpp:1542-1545`）。`CClient::AutoScreenshot_Start`（`client.cpp:3750-3757`）→`TakeScreenshot`（`graphics_threaded.cpp:2706-2712`）**只置标志位、不打日志**，因此“三端零 PNG 且零截图日志”即等于卡在该门槛；只有焦点通过、像素读取失败时才会出现 `graphics_threaded.cpp:725` 的 `Failed to create screenshot`。实测三端均为前者。结论：本环境**无法用像素判定**，六项验收改由服务端快照值判定。
12. **game over 脉冲确实送达客户端**。`sv_ddz_test_gameover` 每 6 秒置位 `m_GameOverTick` 再清零，客户端日志中 `demo_recorder: Stopped/Recording` 同步每 6 秒成对出现，正是 `OnStartGame`（`src/game/client/gameclient.cpp:1975-1976`）在 `GAMESTATEFLAG_GAMEOVER` 下降沿被调用，证明标志位边缘被客户端接收。截图仍不产出，进一步排除“脉冲未送达”这一解释。
13. **验收脚手架必须分工而非互斥**。`CTableSession::Tick`（`session.cpp:895-927`）只在 deadline 到期时对 BIDDING 及以后阶段调 `Delegate`，**LOBBY 无任何自动委托**（`default: m_Deadline = -1`）；而 `BeginBidding` 要求全部座位 connected（`session.cpp:355-362`）。因此只开 `sv_ddz_test_input` 会让牌桌永久停在 LOBBY。最终分工：`sv_ddz_test_auto` 驱动座位 1、2，`sv_ddz_test_input` 经 `HandleDirectInput` 驱动座位 0 的 Ready/叫分/不抢/出牌全阶段。
14. **`HandleDirectInput` 无合成输入入口**。全仓仅 `gamecontext.cpp:1604` 一处调用，位于 `OnClientDirectInput` 内、需要网络包。验收脚手架在 `Tick()` 内以合成 `CNetObj_PlayerInput` 直接调用该函数，命中测试、`m_aLastInput` 边沿、`ApplyInputAction` 与按钮分发均为真实代码路径。
15. **`ViewerRelativeTarget` 的相机换算在默认配置下是恒等**。`CCameraInfo::Reset`（`player.cpp:1164-1170`）置 `m_Zoom = 1.0f`、`m_Deadzone = 0`、`m_FollowFactor = 0`，故 `ConvertTargetToWorld`（`player.cpp:1116-1128`）退化为 `Position + Target`；`Position` 为 `TableOrigin() = (0,0)`。合成输入可直接用 `CLayout::HandCardOffset` 的返回值作为 `m_TargetX/Y`。
16. **一次出牌必须点选该响应的全部牌**。`Play` 按钮分支提交的是全部已选牌（`gamemodes/doudizhu.cpp` 的 `Play` 标签分支），只点一张去跟对子/顺子会被判非法；且 `HitTestHandCard` 只遍历 `min(HandSize, PROTOTYPE_VISIBLE_HAND_CARDS)`（`presentation.cpp:327`），候选牌的下标必须全部落在可见前缀内。输入驱动因此遍历 `LegalResponses`，取第一个全部可命中的响应。
17. **座位 0 无法在出牌时保持朝向对手**。瞄准手牌与看向对手共用 `m_TargetX/Y`，`UpdateLookTarget` 因 `|x| <= |y| * 0.5` 把朝向设为 -1（低头看牌）。故眼朝向验收改以座位 1 为被观察对象：这是该设计下唯一可观测的“看对手”状态，而非测试妥协。
18. **抓拍与环境写入存在相位与时序耦合**。快照按 25 tick 节流覆盖，扫掠每 200 tick 切换，直接拿“最新快照”配“最后一次扫掠”会跨相位误判。扫掠日志因此带 `tick=`，判定脚本按 `[切换 tick, 下次切换 tick)` 窗口取快照；出牌确认日志同样带 `tick=`，第 ⑥ 项按 confirm 后的窗口取快照。此外判定脚本必须等服务端停止写日志后再运行，否则读到半截日志。
19. **牌面材质已扩到 54 张（2026-12-11）**。`tools/doudizhu/generate_assets.py --all` 在 `build-client/data/skins/` 生成 52 张花色牌面加 `ddz1_jb`、`ddz1_jr`，连同 `ddz1_back`、`ddz1_button` 共 56 个文件；旧稿只覆盖 `ddz1_3s/4h/5d/6c/7s/8h` 六张，其余牌面会回退 `default` 而不可读。生成脚本本轮修正三处：点数键从索引改为服务端键名（旧实现 `RANK_LABELS[int(rank)]` 对 `j/q/k/a` 必抛 `KeyError`）、新增 `--all` 与全空默认展开、两字符点数（`10`）缩小字号以免溢出牌框。另修一处遗留缺陷：牌背网格线原先直接画在全图上，越过 192×192 的 body 矩形落到相邻的 `tee_body_outline` 精灵格（实测 11692 个越界不透明像素），现改为独立图层按圆角矩形裁剪后合成。材质齐备只消除“回退 `default`”这一失败模式，**牌面在屏幕上是否可读仍属待判**，须交互式桌面复核。
20. **牌面皮肤名与牌名格式已固定**。`FormatSkinName` 产出 `ddz1_<rank><suit>`，花色后缀 `s/h/c/d`，点数后缀 `3..10/j/q/k/a/2`，大小王固定 `ddz1_jb`、`ddz1_jr`（`cards.cpp` 的 `FormatSkinName`）；`FormatCards` 用**空格**连接多张牌（同文件 `FormatCards`）。判定脚本的通配与切分必须按此实现。
21. **牌背图集的绘制必须在 body 矩形内裁剪**。`tee_body` 只采左上 192×192，但相邻精灵格（`tee_body_outline` 位于 x=3..5 列）也在采样范围内；任何画到全图坐标系的斜线或网格都会溢出到这些格子，客户端会把它当成描边的一部分显示。牌背网格已改为独立图层加圆角矩形 alpha 裁剪后合成，验收脚本对全部 56 个文件断言 body 矩形外 alpha 全 0。
22. **地图文件的整数必须按主机字节序写入（2026-12-11）**。`SwapEndianInPlace` 只在 `CONF_ARCH_ENDIAN_BIG` 下交换（`src/engine/shared/datafile.cpp:30-35`），写入端 `CDataFileWriter::Finish`（`:1265-1295`）与读取端 `CDataFileReader::Open`（`:566`）共用该助手，因此小端主机上 `.map` 内的 header、itemTypes、offsets 与 item payload 都是小端。`tools/doudizhu/make_map.py` 旧稿硬编码 `>` 大端，结构自洽但引擎读出的字段全部错位；现改为按 `sys.byteorder` 选择格式。tile 字节数组不参与交换：`AddData` 原样存储（`:1160-1176`），`src/tools/dummy_map.cpp:55` 也直接传 `CTile` 数组。
23. **专属地图是“内部全 AIR + 外圈 SOLID”，且组偏移必须为 0**。碰撞层直接取 `GameLayer()->m_Width/m_Height`、不读组偏移（`src/game/collision.cpp:56-58`），所以组 `m_OffsetX/m_OffsetY` 必须为 0；地图层 `m_Image = -1`、`m_Color = 255,255,255,255`、`m_Data = 0`，碰撞禁用后角色不会坠落。旧配置用的 `dm1` 地形压在桌面原点，把整张桌子遮住，这是用户实机反馈的直接原因。
24. **`sv_ddz_test_*` 与 `sv_ddz_bots` 是两套互斥的座位驱动**。`BeginBidding` 旧实现对每个座位要求 `m_ClientId >= 0 && m_Connected`，会拒绝 `m_ClientId == -1` 的 bot 座位，使单真人桌在发牌后立即失败；现统一走 `SeatOccupied`（`session.cpp`），与 `StartHand`、`Ready` 一致。`FillBots` 只在 LOBBY、`sv_ddz_bots` 开、`sv_ddz_test_auto` 关、且存在真人座位时补位；真人连接优先占空座，只有空座全部被 bot 占用时才顶替 bot 座位（`OnPlayerConnect` 先 `SetBot(Seat,false)` 再 `SetSeatClient`）。断线不把座位转 bot，避免中途换手。
25. **20 张手牌必须分两行，且按钮命中区要随之上移**。单行 20 张在旧 `HAND_STEP_X = 58` 下跨度超过 1000 单位，远超客户端 `cl_mouse_max_distance`；改为 `HAND_CARDS_PER_ROW = 10`、`HAND_STEP_X = 36`、`HAND_ROW_STEP_Y = 56`、`HAND_Y = 150`，列距小于命中直径，`HitTestHandCard` 因此改为取最近命中而非首个命中。`BUTTON_Y` 由 120 下移到 40 之前的间距 110 已大于 `HAND_HIT_RADIUS + BUTTON_HIT_RADIUS = 64`，否则第一行与选中态手牌会和按钮命中圆重叠；`HandAndButtonHitRegionsDoNotOverlap` 对全部按钮×全部手牌（含选中态）断言中心距大于两半径之和。
26. **地图 sha256 行属 debug 级输出，验收配置需 `loglevel 1`**。`LoadMap` 用 `Console()->Print(OUTPUT_LEVEL_ADDINFO, ...)` 打印地图 sha256（`src/engine/server/server.cpp:3214-3215`），`ADDINFO` 映射为 `LEVEL_DEBUG`（`src/engine/shared/console.cpp:352-360`），默认 `loglevel 0` 会过滤掉它。`server_solo.cfg` 因此显式设 `loglevel 1`，使“确实加载了预期地图”有正面日志证据，而不是只凭“没有报错”推断。
